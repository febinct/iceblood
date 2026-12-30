"""Run one stable DuckDB C extension in DuckDB 2.0.1 and Iceblood."""

import argparse
from pathlib import Path
import tempfile

import duckdb

from check import build, cli, common, package as unstable_package, reference


def package(path, platform, version, release="v1.0.0"):
    # Stable C_STRUCT records the extension API version, independent of the engine.
    fields = ["4", platform, version, release, "C_STRUCT", "", "", ""]
    with path.open("ab") as f:
        f.write(b"\x00\x93\x04\x10duckdb_signature\x80\x04")
        for value in reversed(fields):
            f.write(value.encode().ljust(32, b"\0"))
        f.write(bytes(256))


def database_checks(binary, bridge, folder, platform):
    # Header-only fixtures distinguish preflight rejection from a dlopen
    # error without executing any code from the incompatible release.
    for name, release, reason in (
        ("duckflight", "v0.2.7", "bundled core crashes during initialization"),
        ("duckflight", "v0.2.8", "cannot load DuckDB extension"),
    ):
        with tempfile.TemporaryDirectory(dir=folder) as root:
            path = Path(root) / f"{name}.duckdb_extension"
            package(path, platform, "v1.5.6", release)
            cli(binary, f"{bridge}={path}")("select 1", error=reason)


def pool_checks(binary, bridge, include, folder, platform, db):
    path = folder / "duck_pool_v1.duckdb_extension"
    build("duck_pool_v1.c", include, path)
    package(path, platform, "v1.5.6")
    sql = "select count(*) as n, count(distinct connection_id) as ids from stable_pool()"
    db.execute("load '" + str(path).replace("'", "''") + "'")
    reference(db)(sql, [(16, 16)])
    cli(binary, f"{bridge}={path}", lifecycle=("v1 pool",))(sql, [(16, 16)])
    for name, reason in (
        ("copied_info", "invalid DuckDB extension handle"),
        ("copied_registration", "invalid DuckDB table registration"),
        ("copied_connection", "invalid DuckDB connection for client context"),
        ("copied_disconnect", "invalid DuckDB connection during disconnect"),
    ):
        copied = folder / f"{name}.duckdb_extension"
        copied.hardlink_to(path)
        cli(binary, f"{bridge}={copied}")("select 1", error=reason)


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


def unstable_checks(binary, bridge, include, folder, platform):
    fixture = folder / "duck_unstable_v1.so"
    build("duck_unstable_v1.c", include, fixture)

    def load(name, version, target=platform):
        path = folder / f"{name}.duckdb_extension"
        path.write_bytes(fixture.read_bytes())
        unstable_package(path, target, version)
        return cli(binary, f"{bridge}={path}")

    for key in ("130", "130_min", "144", "144_min", "152", "153", "154", "154_min", "155", "156"):
        run = load("legacy" + key, "v" + ".".join(key[:3]))
        run("select unstable_echo(s) from (values (1, 'abc'), (2, 'longer than twelve')) t(i,s) order by i",
            [("abc",), ("longer than twelve",)])
    for version in ("v1.2.0", "v1.3.1", "v1.4.3", "v1.4.5", "v1.5.0", "v1.5.1", "v1.5.7",
                    "v1.5.5-dev", "v1.5.5\0junk", "v2.0.0", "v2.0.1"):
        load("legacy155", version)("select 1", error="unsupported DuckDB unstable C API version")
    for name, version in (("legacy152", "v1.5.5"), ("legacy156", "v1.5.5"), ("legacy_null", "v1.5.5"),
                          ("legacy130_min", "v1.5.4"), ("legacy154_min", "v1.4.4"), ("legacy144", "v1.3.0")):
        load(name, version)("select 1", error="unsupported DuckDB C API version requested during initialization")
    load("legacy155", "v1.5.5", "other")("select 1", error="expected DuckDB platform")
    load("missing", "v1.5.5")("select 1", error="missing DuckDB C v1 entry point missing_init_c_api")
    print("ok DuckDB unstable C v1 adapter", flush=True)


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
        # Same release and API as the rejected initializer, using the
        # public database handle to register real scalars and aggregates.
        package(fixture, platform, "v1.5.6", "v0.2.7")
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        checks(reference(db))
        reference(db)("select legacy_array([1::bigint, 2]::bigint[2])[2]", [(2,)])
        print("ok DuckDB C v1 reference", flush=True)

        bridge = args.bridge.resolve()
        database_checks(args.iceblood, bridge, fixture.parent, platform)
        pool_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent, platform, db)
        plugin = f"{bridge}={fixture}"
        run = cli(args.iceblood, plugin, lifecycle=("legacy", "connection"))
        checks(run)
        run("select legacy_array([1::bigint, 2])[2]", [(2,)])
        run("select legacy_array([i, null::bigint])[1], legacy_array([i, null::bigint])[2] "
            "from range(3) t(i) order by i", [(0, None), (1, None), (2, None)])
        for arg in ("[1::bigint]", "[1::bigint, 2, 3]"):
            run(f"select legacy_array({arg})", error="ARRAY length mismatch")
        # Iceblood starts a second partial state at row 4096.
        run("select legacy_total(case when i = 4096 then -124 else i end) from range(8193) t(i)",
            error="combine rejected -124")
        cli(args.iceblood, f"{bridge}={wrong}")("select 1", error="unsupported DuckDB C API version")
        print("ok Iceblood DuckDB C v1 adapter", flush=True)

        from duck_bind_v1 import checks as bind_checks
        from duck_arrow_v1 import checks as arrow_checks
        from duck_replace_v1 import checks as replace_checks
        from duck_files_v1 import checks as file_checks
        from duck_nested_v1 import checks as nested_checks
        from duck_query_v1 import checks as query_checks
        from duck_table_v1 import checks as table_checks

        unstable_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent, platform)
        file_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent)
        nested_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent)
        table_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent)
        bind_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent)
        arrow_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent, platform)
        replace_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent)
        query_checks(args.iceblood, bridge, args.duckdb_include, fixture.parent, platform)


if __name__ == "__main__":
    main()
