"""Run one stable DuckDB C extension in DuckDB 2.0.1 and Iceblood."""

import argparse
from pathlib import Path
import tempfile

import duckdb

from check import build, cli, common, reference


def package(path, platform, version):
    # Stable C_STRUCT records the extension API version, independent of the engine.
    fields = ["4", platform, version, "v1.0.0", "C_STRUCT", "", "", ""]
    with path.open("ab") as f:
        f.write(b"\x00\x93\x04\x10duckdb_signature\x80\x04")
        for value in reversed(fields):
            f.write(value.encode().ljust(32, b"\0"))
        f.write(bytes(256))


def checks(run):
    common(run, "legacy")
    run("select legacy_list([1::bigint, null, -3])[3] as n, legacy_list([1::bigint, null])[2] as missing, "
        "length(legacy_list([]::bigint[])) as empty, legacy_list(null::bigint[]) is null as absent",
        [(-3, None, 0, True)])
    run("select n from legacy_empty()", [])
    run("select sum(legacy_constant(i)) from range(4099) t(i)", [(4099 * 42,)])
    run("select legacy_rows(x), legacy_rows(x) filter(where x is not null) "
        "from (values (1::bigint), (null), (2)) t(x)", [(3, 2)])
    run("select legacy_rows(i) from range(0) t(i)", [(None,)])
    # capi_quack multiplies only when the input has no allocated validity mask.
    run("select legacy_mask(i) from range(4) t(i) order by i", [(0,), (2,), (4,), (6,)])
    run("select legacy_mask(case when i=1 then null else i end) from range(4) t(i) order by i",
        [(2,), (None,), (4,), (5,)])
    run("select legacy_text(x) from (values (0, ''), (1, 'café'), (2, null), "
        "(3, 'abcdefghijkl'), (4, 'abcdefghijklm')) t(i, x) order by i",
        [("",), ("café",), (None,), ("abcdefghijkl",), ("abcdefghijklm",)])
    run("select hex(legacy_blob(unhex('00ff00112233445566778899abcdef')))",
        [("00FF00112233445566778899ABCDEF",)])
    run("select legacy_total(legacy_shift(case when i in (63, 64, 65, 2047, 2048) "
        "then null else i end)) from range(8193) t(i)",
        [(sum(42 if i in (63, 64, 65, 2047, 2048) else i + 2 for i in range(8193) if i != 3),)])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("duckdb_include", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp, duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        fixture = Path(tmp).resolve() / "legacy.duckdb_extension"
        build("legacy.c", args.duckdb_include, fixture)
        platform = db.execute("pragma platform").fetchone()[0]
        wrong = fixture.parent / "future" / fixture.name
        wrong.parent.mkdir()
        wrong.write_bytes(fixture.read_bytes())
        package(wrong, platform, "v1.6.0")
        package(fixture, platform, "v1.5.6")
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        checks(reference(db))
        reference(db)("select legacy_array([1::bigint, 2]::bigint[2])[2]", [(2,)])
        print("ok DuckDB C v1 reference", flush=True)

        bridge = args.bridge.resolve()
        plugin = f"{bridge}={fixture}"
        run = cli(args.iceblood, plugin, lifecycle=("legacy", "connection"))
        checks(run)
        # Fixed-size arrays still have no native type. Only this sibling is skipped.
        p = run("select legacy_array([1::bigint, 2])", error="there is no function legacy_array")
        skipped = [line for line in p.stderr.splitlines() if "DuckDB partial:" in line]
        if len(skipped) != 1 or "legacy_array" not in skipped[0]:
            raise AssertionError(f"expected only legacy_array to be skipped\n{p.stderr}")
        # Iceblood starts a second partial state at row 4096.
        run("select legacy_total(case when i = 4096 then -124 else i end) from range(8193) t(i)",
            error="combine rejected -124")
        cli(args.iceblood, f"{bridge}={wrong}")("select 1", error="unsupported DuckDB C API version")
        print("ok Iceblood DuckDB C v1 adapter", flush=True)

        from duck_bind_v1 import checks as bind_checks
        from duck_arrow_v1 import checks as arrow_checks
        from duck_replace_v1 import checks as replace_checks
        from duck_nested_v1 import checks as nested_checks
        from duck_query_v1 import checks as query_checks
        from duck_table_v1 import checks as table_checks

        nested_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent)
        table_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent)
        bind_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent)
        arrow_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent, platform)
        replace_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent)
        query_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent, platform)


if __name__ == "__main__":
    main()
