"""Run one stable DuckDB C extension in DuckDB 2.0.1 and Iceblood."""

import argparse
import json
from pathlib import Path
import subprocess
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


def partial_registration(binary, plugin):
    p = subprocess.run([binary, "--no-init", "--mode", "json", "--extension", plugin,
                        "select legacy_shift(5::bigint) as n"], text=True, capture_output=True, timeout=30)
    skipped = any("DuckDB partial:" in line and "legacy_empty" in line for line in p.stderr.splitlines())
    if p.returncode or not skipped or json.loads(p.stdout) != [{"n": 7}]:
        raise AssertionError(f"expected skipped table and working scalar\n{p.stderr}\n{p.stdout}")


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
        reference(db)("select legacy_list([1::bigint, 2])", [([1, 2],)])
        reference(db)("select n from legacy_empty()", [])
        print("ok DuckDB C v1 reference", flush=True)

        bridge = args.bridge.resolve()
        plugin = f"{bridge}={fixture}"
        partial_registration(args.iceblood, plugin)
        run = cli(args.iceblood, plugin, lifecycle=("legacy", "connection"))
        checks(run)
        # A list overload is outside the native ABI. Its siblings still run.
        run("select legacy_list([1::bigint, 2])", error="there is no function legacy_list")
        # Iceblood starts a second partial state at row 4096.
        run("select legacy_total(case when i = 4096 then -124 else i end) from range(8193) t(i)",
            error="combine rejected -124")
        cli(args.iceblood, f"{bridge}={wrong}")("select 1", error="unsupported DuckDB C API version")
        print("ok Iceblood DuckDB C v1 adapter", flush=True)


if __name__ == "__main__":
    main()
