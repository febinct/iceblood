"""Exercise the C++ adapter without DuckDB headers, binaries or Python bindings."""

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

from check import HERE, cli, common


def build(out, source="cpp_fixture.cpp", flags=()):
    cxx = shlex.split(os.environ.get("CXX", "c++"))
    subprocess.run([*cxx, "-std=c++17", "-D_GLIBCXX_USE_CXX11_ABI=1", "-Wall", "-Wextra", "-Werror",
                    "-fPIC", "-fvisibility=hidden", "-shared", *flags, HERE / source, "-o", out], check=True)


def package(path, platform="linux_arm64", version="v2.0.1", abi="CPP", release="v1.0.0"):
    fields = ["4", platform, version, release, abi, "", "", ""]
    with path.open("ab") as f:
        f.write(b"\x00\x93\x04\x10duckdb_signature\x80\x04")
        for value in reversed(fields):
            f.write(value.encode().ljust(32, b"\0"))
        f.write(bytes(256))


def queries(run):
    common(run, "cpp")
    run("select abs(-8) as a, CppFixture.Abs(-8) as b, read_text(40) as c", [(8, -6, 42)])
    run("select max(i) as a, cppfixture.max(i) as b from range(4) t(i)", [(3, 6)])
    run("select upper('x') as a, remaining as b from upper(2) order by i", [("X", 1), ("X", 0)])
    run("select * from cppfixture.read_blob(2) order by i", [(0, 1), (1, 0)])
    run("prepare p as select cppfixture.abs(?::bigint); execute p(40)", [(42,)])
    run("select cppfixture.abs('40.25')", [(42,)])
    run("select cppfixture.abs('oops')", error="'oops' isn't an BIGINT")
    run("select cppfixture.abs('40'::varchar)", error="no overload of cppfixture.abs")
    run("select schema_name, function_name, function_type, parameter_types[1] as arg, return_type "
        "from duckdb_functions() where extension_name='cppfixture' and "
        "function_name in ('abs', 'max', 'read_blob') order by function_name",
        [("cppfixture", "abs", "scalar", "BIGINT", "BIGINT"),
         ("cppfixture", "max", "aggregate", "BIGINT", "BIGINT"),
         ("cppfixture", "read_blob", "table", "BIGINT", None)])
    run("pragma cpp_start; pragma CPP_QUERY(39)", [(42,)])
    run("pragma cpp_query(n = 44, bias = -2)", [(42,)])
    run("set variable probe = 42; pragma cpp_label('café:42')", [(42,)])
    run("pragma cpp_nested_options([7, null, 35])", [(42,)])
    run("pragma cpp_nested_options([7, null, 33], checks := map {'n': 2})", [(42,)])
    run("pragma cpp_nested_options([7, null, 33], checks := [2])", error="no matching PRAGMA overload")
    run("pragma cpp_query(NULL)", error="PRAGMA rejects NULL")
    run("pragma cpp_query(1, n = 2)", error="no matching PRAGMA overload")
    run("pragma cpp_query(-1)", error="single query")
    run("pragma cpp_query(-2)", error="end of the statement")
    run("pragma cpp_query(-3)", error="single query")
    run("pragma cpp_query = 42", error="the option cpp_query")
    run("set lock_configuration=true; pragma cpp_start", error="configuration is locked")
    run("pragma no_such_call", error="there is no PRAGMA")
    run("select cpp_shift()", [(37,)])
    run("select cpp_weighted(3)", [(6,)])
    run("select cpp_weighted(factor := 5, x := 3)", [(15,)])
    run("select cpp_weighted(3, 7, 9, factor := 4)", [(76,)])
    run("select cpp_weighted(3, factor := null::bigint)", [(None,)])
    run("select cpp_weighted(" + ", ".join(["1"] * 63) + ")", [(126,)])
    run("select cpp_keywords(left_value := i, right_value := 2::bigint) from range(3) t(i) order by i",
        [(-2,), (-1,), (0,)])
    run("select cpp_weighted_sum(i) from range(17) t(i)", [(272,)])
    run("select cpp_weighted_sum(i, i + 1, factor := 3) from range(4097) t(i)", [(4097 ** 2 * 3,)])
    run("select cpp_lists(['one', 'two']) as a, cpp_lists([1,2]) as b", [(101, 101)])
    run("select cpp_lists(1::bigint)", error="no overload of cpp_lists takes (BIGINT)")
    run("select sum(cpp_literal(-2::bigint, i)) from range(8193) t(i)", [(sum(range(8193)) - 2 * 8193,)])
    run("select cpp_literal(7::bigint, i) from range(1) t(i)", [(7,)])
    run("select cpp_literal(i, i) from range(1) t(i)", error="expected a bound constant")
    run("select count(distinct cpp_next()) from range(100)", [(100,)])
    run("select count(distinct cpp_stable()) from range(8193)", [(1,)])
    run("set variable saved = cpp_stable(); "
        "select getvariable('saved') as val, cpp_stable() as fresh", [(1, 2)])
    run("select cpp_named(t.price) as alpha, cpp_named(t.price) as beta "
        'from (values (42::bigint)) t("Price")', [(11, 12)])
    run("select cpp_named(i+1) as beta from range(1) t(i)", [(22,)])
    run("select cpp_capture(left_value, right_value) from (values (40::bigint, 5::bigint)) "
        "t(left_value, right_value)", [(35,)])
    run("select cpp_draw(i) <> cpp_draw(i) from range(8193) t(i)", [(True,)])
    run("select cpp_draw(i) <> cpp_draw(i) from range(0) t(i)", [(True,)])
    run("select count(*) from (select i, cpp_ordered() as n from range(131073) t(i)) q "
        "where n <> i + 1", [(0,)])
    run("select cpp_bad_bind(1::bigint)", error="scalar bind changed")
    run("select try(cpp_shift(i-123)) from range(3) t(i) order by i", [(None,), (-120,), (-119,)])
    result = run("select cpp_text(s) from (values (0, ''), (1, 'café'), (2, null), "
                 "(3, 'abcdefghijkl'), (4, 'abcdefghijklm')) t(i, s) order by i",
                 [("",), ("café",), (None,), ("abcdefghijkl",), ("abcdefghijklm",)])
    skipped = [line for line in result.stderr.splitlines() if "DuckDB partial:" in line]
    expected = ("cpp_nested_choice",)
    if len(skipped) != len(expected) or not all(any(f"cppfixture: {name}:" in line for line in skipped)
                                                for name in expected):
        raise AssertionError(f"unexpected partial registration warnings\n{result.stderr}")
    run("select cpp_any(1::bigint) as a, cpp_any('abc'::varchar) as b, "
        "cpp_any(null::double) as c, cpp_any(3::decimal(8,2)) as d",
        [(777, 25, -23, 21)])
    run("select cpp_any(s) from (values (1, 'x'), (2, null)) t(i, s) order by i", [(25,), (-25,)])
    run("select cpp_optional_any() as a, cpp_optional_any(7::integer) as b", [(-1, 13)])
    run("select cpp_any([1, 2]) as a, cpp_any({'x': ['text', null]}) as b", [(101, 100)])
    run('select अनुवाद(41) as a, "अनुवाद"(41) as b, "++"(अनुवाद(42), 1) as c', [(42, 42, 42)])
    for op in ("->>", "<=>", "/", "<@", "**", "operator(->>)"):
        run(f"select x {op} 2 from (select अनुवाद(i) as x from range(3) t(i)) order by x",
            [(-1,), (0,), (1,)])
    run("""select '{"n":42}'->>'n' as a, [1,0] <=> [0,1] as b, 84 / 2 as c,
           [1] <@ [1,2] as d, 2 ** 3 as e""", [("42", 1.0, 42.0, True, 8.0)])
    run("select cpp_alias(3::bigint) as a, cpp_alias(i) as b from range(2) t(i) order by i", [(4, 1), (4, 2)])
    run("select cpp_any(x) as a, cpp_any(x::bigint) as b, cpp_ambiguous(x) as c "
        "from (select cpp_alias(3::bigint) x) t", [(5, 777, 5)])
    run("select cpp_ambiguous(3::bigint)", error="ambiguous call")
    run("select cpp_any(i), cpp_ambiguous(i) from cpp_distances() order by i", [(1, 1), (2, 2)])
    run("select cpp_nested_choice({'outer_field': {'x': 42::bigint}})", [(1,)])
    run("select cpp_any_sum(s) as a, cpp_any_sum(i) as b from (values (1::bigint, 'x'), (2, null)) t(i, s)",
        [(25, 28)])
    run("select cpp_bound_sum(i::bigint) as a, (cpp_bound_sum(i::smallint)).total as b "
        "from range(8193) t(i)", [(8193 * 14, 8193 * 12)])
    run("select (cpp_bound_sum(i::smallint)).total from range(0) t(i)", [(0,)])
    run("select i % 2 as k, (cpp_bound_sum([i])).total from range(5) t(i) group by k order by k",
        [(0, 303), (1, 202)])
    run("select cpp_unresolved_sum(i) from range(1) t(i)", error="aggregate bind left its result type unresolved")
    run("select cpp_any_sum(i::double) from range(0) t(i)", [(-23,)])
    run("select cpp_any_sum(i::smallint) from range(8193) t(i)", [(8193 * 12,)])
    run("select cpp_any_sum([i, i+1]) from range(3) t(i)", [(303,)])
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
    run("select * from cpp_dispatch(3::bigint, 'abc', [2, 3])", [(0, 2), (1, 1), (2, 0)])
    run("select * from cpp_dispatch(91::bigint)", error="missing C++ table scan callback after bind")
    source = "(select 3::bigint as k, 7::bigint as delta)"
    run(f"select * from cpp_dispatch_input(2::bigint, {source})", [(12,), (-1,), (-1,)])
    run(f"select * from cpp_dispatch_input(92::bigint, {source})", error="finalizer requires an input function")
    run("select * from cpp_echo(4294967297)", [(4294967297,), (4294967297,)])
    run("select * from cpp_echo(null::bigint)", [(None,), (None,)])
    run("select * from cpp_echo(-11)", [(-11,)])
    run("select * from cpp_echo(-12)", error="blocked C++ table inputs are unsupported")
    run("select * from cpp_echo(-13)", error="invalid C++ table input result")
    run("select * from cpp_echo(-14)", error="echo rejected second call")
    run("select * from cpp_echo(-14) limit 1", [(-14,)])
    run("select * from cpp_input(2, (select 3::bigint as k, 7::bigint as delta))", [(12,), (-1,), (-1,)])
    run("select * from cpp_input(2, (select null::bigint as k, 7::bigint as delta))", [(None,), (-1,), (-1,)])
    # A filtered first batch, a full second batch, a tail and two flushes.
    batches = "cpp_input(2, (select i - 2048 as k, 5::bigint as delta from range(4100) t(i) order by i))"
    run(f"select count(*) as c, sum(n) as s from {batches}", [(2054, sum(range(7, 2059)) - 4101)])
    run(f"select n from {batches} limit 2", [(7,), (8,)])
    run("select * from cpp_input(2, (select i as k, i as delta from range(0) t(i)))", [(0,), (-1,)])
    run("select * from cpp_input(2, (select 3::bigint as k))", error="bad relation schema")
    run("select * from cpp_input(2, 'select 1')", error="no overload")
    run("select * from cpp_input(2, (select 1), (select 2))", error="only one TABLE argument")
    run("select * from cpp_tally(3)", [(0,), (3,)])
    run("select * from cpp_tally(3, 4, 5, extra := 10::bigint, subtract := 7::bigint)", [(0,), (15,)])
    run(f"select * from cpp_tally({','.join(map(str, range(1, 64)))}, subtract := 1::bigint)",
        [(0,), (sum(range(1, 64)) - 1,)])
    run("select * from cpp_tally(3, mystery := 'text')", error="expected a BIGINT option")
    run(f"select * from cpp_tally({','.join(map(str, range(1, 130)))}, subtract := 1::bigint)",
        [(0,), (sum(range(1, 130)) - 1,)])
    run("select * from cpp_typed_tally(3, extra := '11', subtract := 2)", [(0,), (12,)])
    run("select * from cpp_typed_tally(3, extra := 'bad')", error="BIGINT")
    run("select * from cpp_wide_options(2)", [(0,), (5,)])
    run("select * from cpp_wide_options(2, STRIDE := '13')", [(0,), (13,)])
    run("select * from cpp_wide_options(2, increment := 7)", [(0,), (7,)])
    run("select * from cpp_wide_options(2, step := null)", [])
    run("select * from cpp_wide_options(2, step := 1, increment := 2)", error="duplicate C++ table argument stride")
    run("select * from cpp_options(2)", [(0,), (5,)])
    run("select * from cpp_options(2, stride := 7)", [(0,), (7,)])
    run("select * from cpp_options(2, stride := '42')", [(0,), (42,)])
    run("select * from cpp_options(2, INCREMENT := 8)", [(0,), (8,)])
    run("select * from cpp_options(2, stride := 1, increment := 2)", error="duplicate C++ table argument stride")
    run("select * from cpp_options(2, stride := null::bigint)", [])
    run("select * from cpp_options(2, untyped := 'text')", [(0,), (25,)])
    run("select * from cpp_options(2, untyped := null::double)", [(0,), (-23,)])
    run("select * from cpp_options(2, untyped := [2,4])", [(0,), (101,)])
    run("select * from cpp_option_choice(2::bigint, untyped := 7::bigint)", [(0,), (14,)])
    # The exact positional overload accepts a BIGINT option. A failed cast
    # must not fall back to the ANY positional overload with an ANY option.
    run("select * from cpp_option_choice(2::bigint, increment := '42')", [(0,), (42,)])
    run("select * from cpp_option_choice(2::bigint, increment := 'abc')", error="BIGINT")
    for option in ("missing := 3", "7"):
        run(f"select * from cpp_options(2, {option})", error="no overload")
    run("select * from cpp_steps()", [(0,), (2,), (4,)])
    run("select * from cpp_steps(count := 2)", [(0,), (2,)])
    run("select * from cpp_steps(step := -3)", [(0,), (-3,), (-6,)])
    run("select * from cpp_steps(2, step := null::bigint)", [])
    run("select * from cpp_steps(null::bigint)", [])
    run("select * from cpp_steps(2, 4)", error="no overload")
    run("select * from cpp_any_steps()", [(0,), (14,)])
    run("select * from cpp_any_steps(step := 'text')", [(0,), (25,)])
    run("select * from cpp_any_steps(step := null::double)", [(0,), (-23,)])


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

        from cpp_dependencies import checks as dependency_checks, fixtures as dependency_fixtures
        from cpp_planning import checks as planning_checks
        from cpp_query import checks as query_checks
        from cpp_ureplace import checks as replacement_checks
        graph = fixture.parent / "package graph; mode = test"
        graph.mkdir()
        for patch in (0, 1):
            dependency_fixtures(graph / str(patch), patch)
            connection = fixture.parent / str(patch) / "cppquery.duckdb_extension"
            connection.parent.mkdir()
            flags = [f"-DIB_DUCKDB_PATCH={patch}"]
            planning = connection.with_name("cppplanning.duckdb_extension")
            build(planning, "cpp_planning.cpp", flags)
            package(planning, version=f"v2.0.{patch}")
            planning_checks(args.iceblood, bridge, planning)
            replacement = connection.with_name("cppureplace.duckdb_extension")
            build(replacement, "cpp_ureplace.cpp", flags)
            package(replacement, version=f"v2.0.{patch}")
            replacement_checks(args.iceblood, bridge, replacement)
            build(connection, "cpp_query.cpp", flags)
            package(connection, version=f"v2.0.{patch}")
            query_checks(args.iceblood, bridge, connection)
        dependency_checks(args.iceblood, bridge, graph)

        from cpp_table import check_table
        from cpp_fault import checks as fault_checks

        check_table(bridge, fixture)
        fault_checks(args.iceblood, bridge, fixture.parent)
        print("ok Iceblood DuckDB C++ adapter", flush=True)


if __name__ == "__main__":
    main()
