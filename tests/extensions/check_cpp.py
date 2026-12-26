"""Exercise the C++ adapter without DuckDB headers, binaries or Python bindings."""

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

from check import HERE, cli, common


def build(out, source="cpp_fixture.cpp"):
    cxx = shlex.split(os.environ.get("CXX", "c++"))
    subprocess.run([*cxx, "-std=c++17", "-D_GLIBCXX_USE_CXX11_ABI=1", "-Wall", "-Wextra", "-Werror",
                    "-fPIC", "-fvisibility=hidden", "-shared", HERE / source, "-o", out], check=True)


def package(path, platform="linux_arm64", version="v2.0.1", abi="CPP"):
    fields = ["4", platform, version, "v1.0.0", abi, "", "", ""]
    with path.open("ab") as f:
        f.write(b"\x00\x93\x04\x10duckdb_signature\x80\x04")
        for value in reversed(fields):
            f.write(value.encode().ljust(32, b"\0"))
        f.write(bytes(256))


def queries(run):
    common(run, "cpp")
    run("select cpp_shift()", [(37,)])
    run("select sum(cpp_literal(-2::bigint, i)) from range(8193) t(i)", [(sum(range(8193)) - 2 * 8193,)])
    run("select cpp_literal(7::bigint, i) from range(1) t(i)", [(7,)])
    run("select cpp_literal(i, i) from range(1) t(i)", error="expected a bound constant")
    run("select count(distinct cpp_next()) from range(100)", [(100,)])
    run("select cpp_bad_bind(1::bigint)", error="scalar bind changed")
    run("select try(cpp_shift(i-123)) from range(3) t(i) order by i", [(None,), (-120,), (-119,)])
    result = run("select cpp_text(s) from (values (0, ''), (1, 'café'), (2, null), "
                 "(3, 'abcdefghijkl'), (4, 'abcdefghijklm')) t(i, s) order by i",
                 [("",), ("café",), (None,), ("abcdefghijkl",), ("abcdefghijklm",)])
    skipped = [line for line in result.stderr.splitlines() if "DuckDB partial:" in line]
    if len(skipped) != 3 or not all(any(f"cppfixture: {name}:" in line for line in skipped)
                                    for name in ("cpp_text", "cpp_options", "cpp_stable")):
        raise AssertionError(f"unexpected partial registration warnings\n{result.stderr}")
    run("select hex(cpp_text('a' || chr(0) || 'bcdefghijkl'))", [("610062636465666768696A6B6C",)])
    result = run("select cpp_total(cpp_shift(case when i in (63,64,65,2047,2048) then null else i end)) "
                 "from range(8193) t(i)",
                 [(sum(42 if i in (63, 64, 65, 2047, 2048) else i+2 for i in range(8193) if i != 3),)])
    if not re.search(r"[1-9]\d* combined", result.stderr):
        raise AssertionError(f"missing aggregate combine\n{result.stderr}")
    run("select cpp_nulls(i) as n, cpp_nulls(i) filter (where i is not null) as known, "
        "cpp_nulls(i) filter (where i is null) as missing from (values (1::bigint), (null), (null), (7)) t(i)",
        [(2, 0, 2)])
    run("select cpp_nulls(case when i % 65 = 0 then null else i end) from range(8193) t(i)",
        [(len(range(0, 8193, 65)),)])
    run("select * from cpp_rows(null::bigint)", [])
    run("select * from cpp_rows(41) limit 3 offset 16", [(16, 24), (17, 23), (18, 22)])
    run("select sum(remaining) from cpp_rows(4113)", [(sum(range(4113)),)])
    run("select * from cpp_rows(4113) limit 1", [(0, 4112)])
    run("select * from cpp_rows(-1)", error="negative row count")
    run("select * from cpp_rows(124)", error="local init rejected 124")
    run("select * from cpp_rows(125)", error="scan rejected 125")
    run("select * from cpp_echo(4294967297)", [(4294967297,), (4294967297,)])
    run("select * from cpp_echo(null::bigint)", [(None,), (None,)])
    run("select * from cpp_echo(-11)", [(-11,)])
    run("select * from cpp_echo(-12)", error="blocked C++ table inputs are unsupported")
    run("select * from cpp_echo(-13)", error="invalid C++ table input result")
    run("select * from cpp_echo(-14)", error="echo rejected second call")
    run("select * from cpp_echo(-14) limit 1", [(-14,)])
    run("select * from cpp_options(2)", [(0,), (5,)])
    run("select * from cpp_options(2, stride := 7)", [(0,), (7,)])
    run("select * from cpp_options(2, stride := null::bigint)", [])
    for option in ("untyped := 7", "missing := 3", "7"):
        run(f"select * from cpp_options(2, {option})", error="no overload")
    run("select * from cpp_steps()", [(0,), (2,), (4,)])
    run("select * from cpp_steps(count := 2)", [(0,), (2,)])
    run("select * from cpp_steps(step := -3)", [(0,), (-3,), (-6,)])
    run("select * from cpp_steps(2, step := null::bigint)", [])
    run("select * from cpp_steps(null::bigint)", [])
    run("select * from cpp_steps(2, 4)", error="no overload")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    args = parser.parse_args()
    bridge = args.bridge.resolve()
    with tempfile.TemporaryDirectory() as tmp:
        fixture = Path(tmp).resolve() / "cppfixture.duckdb_extension"
        build(fixture)
        for key, value, message in [
            ("version", "v2.0.2", "unsupported DuckDB C++ version"),
            ("platform", "windows_amd64", "unsupported DuckDB C++ platform"),
            ("abi", "C_STRUCT", "not a DuckDB C++ extension"),
        ]:
            wrong = fixture.parent / key / fixture.name
            wrong.parent.mkdir()
            wrong.write_bytes(fixture.read_bytes())
            package(wrong, **{key: value})
            result = cli(args.iceblood, f"{bridge}={wrong}")("select 1", error=message)
            if "cpp close:" in result.stderr:
                raise AssertionError(f"opened incompatible extension for {key}\n{result.stderr}")
        package(fixture)
        queries(cli(args.iceblood, f"{bridge}={fixture}", lifecycle=("cpp",)))

        from cpp_table import check_table
        from cpp_fault import checks as fault_checks

        check_table(bridge, fixture)
        fault_checks(args.iceblood, bridge, fixture.parent)
        print("ok Iceblood DuckDB C++ adapter", flush=True)


if __name__ == "__main__":
    main()
