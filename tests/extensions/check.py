"""Test the native extension API. Optional adapter tests require duckdb==2.0.1."""

import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent


def build(source, include, out):
    cc = shlex.split(os.environ.get("CC", "cc"))
    subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fPIC", "-shared",
                    "-I", include, HERE / source, "-o", out], check=True)


def package(path, platform, version="v2.0.1"):
    # DuckDB's unsigned extension footer (scripts/append_metadata.cmake).
    fields = ["4", platform, version, "v1.0.0", "C_STRUCT_UNSTABLE", "", "", ""]
    with path.open("ab") as f:
        f.write(b"\x00\x93\x04\x10duckdb_signature\x80\x04")
        for value in reversed(fields):
            f.write(value.encode().ljust(32, b"\0"))
        f.write(bytes(256))


def cli(binary, *plugins, lifecycle=(), safe=False, workers=4, memory=None, options=()):
    command = [binary, "--no-init", "--workers", str(workers), "--mode", "json"]
    if memory is not None:
        command.extend(["--memory", str(memory)])
    command.extend(options)
    for plugin in plugins:
        command.extend(["--extension", plugin])

    if safe:
        command.append("--safe-mode")

    def run(sql, expected=None, error=None):
        p = subprocess.run([*command, sql], text=True, capture_output=True, timeout=30)
        detail = f"{p.args!r}\nexit {p.returncode}\n{p.stderr}\n{p.stdout}"
        if error:
            if p.returncode <= 0 or error.lower() not in p.stderr.lower():
                raise AssertionError(f"expected error {error!r}\n{detail}")
        else:
            if p.returncode:
                raise AssertionError(detail)
            result = [tuple(row.values()) for row in json.loads(p.stdout)]
            if result != expected:
                raise AssertionError(f"expected {expected!r}\n{detail}")
        if safe and "native init" in p.stderr:
            raise AssertionError(f"loaded extension in safe mode\n{detail}")
        for name in lifecycle:
            if p.stderr.count(f"{name} close:") != 1 or f"{name} close: 0 live" not in p.stderr:
                raise AssertionError(f"missing release, destroy or close\n{detail}")

        return p

    return run


def reference(db):
    import duckdb

    def run(sql, expected=None, error=None):
        try:
            got = db.execute(sql).fetchall()
        except duckdb.Error as e:
            if error and error in str(e):
                return
            raise
        if error or got != expected:
            raise AssertionError(f"DuckDB: {sql}\nexpected {error or expected!r}, got {got!r}")

    return run


def common(run, prefix):
    shift, total = prefix + "_shift", prefix + "_total"
    run(f"select {shift}(x) from (values (0, null::bigint), (1, 3), (2, 7)) t(i, x) order by i",
        [(42,), (None,), (9,)])
    run(f"select {total}(i) from range(0) t(i)", [(None,)])
    run(f"select {total}(null::bigint) from range(10)", [(None,)])
    run(f"select i % 3 as k, {total}(i) filter (where i % 3 <> 1) as s "
        "from range(15001) t(i) group by i % 3 order by k",
        [(k, None if k == 1 else sum(range(k, 15001, 3))) for k in range(3)])
    run(f"select {total}({shift}(case when i % 65 = 0 then null else i end)) from range(20003) t(i)",
        [(sum(42 if i % 65 == 0 else i + 2 for i in range(20003) if i != 3),)])
    run(f"select {shift}(-123::bigint)", error="scalar rejected -123")
    run(f"select {total}(i - 5123) from range(9000) t(i)", error="aggregate rejected -123")


def vectors(run):
    run("select duck_text(x) from (values (0, ''), (1, 'café'), (2, null), (3, 'abcdefghijklm'), "
        "(4, 'abcdefghijkl')) t(i, x) order by i",
        [("",), ("café",), (None,), ("abcdefghijklm",), ("abcdefghijkl",)])
    run("select hex(duck_blob(unhex('00ff00112233445566778899abcdef')))", [("00FF00112233445566778899ABCDEF",)])
    run("select duck_bool(i = 1) as b, duck_int(i::integer, 1::bigint) as n, "
        "duck_double(i::double + 0.25) as d from range(3) t(i) order by i",
        [(False, -1, 0.25), (True, 0, 1.25), (False, 1, 2.25)])
    run("select duck_text('A' collate nocase) = 'a'", [(True,)])
    run("select duck_shift(-124::bigint) as probe, duck_shift(-125::bigint) as reused", [(-122, -123)])
    run("select duck_unsigned(18446744073709551615::ubigint)", [(2**64 - 1,)])


def native_checks(binary, path):
    run = cli(binary, path, lifecycle=("native",))
    cli(binary, path, safe=True)("select 1", error="--safe-mode disables --extension")
    common(run, "native")
    run("select native_sub(nullif(i, 1), nullif(3 - i, 1)) from range(4) t(i) order by i",
        [(-3,), (None,), (None,), (3,)])
    run("select count(distinct native_next()) from range(100)", [(100,)])
    run("select case when i > 0 then native_shift(i - 123) else 0 end as guarded, "
        "try(native_shift(i - 123)) as attempted from range(3) t(i) order by i",
        [(0, None), (-120, -120), (-119, -119)])
    run("select try(native_shift(i - 123) = 0 or native_shift(i) = 2) as disjunction, "
        "try(native_shift(i - 123) = 0 and native_shift(i) <> 2) as conjunction from range(1) t(i)",
        [(True, False)])
    run("select coalesce(nullif(i, 1), native_shift(i - 123)) from range(3) t(i) order by i",
        [(0,), (-120,), (2,)])
    run("select sum(native_shift(i - 123)) filter (where i > 0) from range(3) t(i)", [(-239,)])
    run("select count(*) from range(100) where native_next() <> native_next()", [(100,)])
    run("select native_next() between 1 and 1", [(True,)])
    run("select case native_next() when 2 then 9 when 1 then 7 end", [(7,)])
    run("select native_next() in (2, i+1) from range(1) t(i)", [(True,)])
    run("select count(distinct native_next()) from (values (1),(1),(2)) l(i) "
        "join (values (1),(1),(2)) r(j) on l.i=r.j", [(5,)])
    run("select sum(n), sum(j) from (select native_next() as n, r.j from range(2) l(i) "
        "asof join range(2) r(j) on l.i >= r.j)", [(3, 1)])
    run("select sum(s) from (select i::hugeint + 9223372036854775808 as k, "
        "sum(native_next()) as s from range(2) t(i) group by 1)", [(3,)])
    run("select i, sum(native_next()) as s, native_total(i) from range(2) t(i) "
        "group by grouping sets ((i),()) order by i nulls last", [(0, 1, 0), (1, 2, 1), (None, 3, 1)])
    run("create sequence s; select case when native_next()=1 then nextval('s') else -1 end", [(1,)])
    run("create sequence s; select coalesce(nullif(native_next(),1), nextval('s'))", [(1,)])
    run("create sequence s; select native_total(nextval('s')) filter (where i>0), count(*) "
        "from range(2) t(i)", [(1, 2)])
    empty = cli(binary, f"{path}=empty-zero", lifecycle=("native",))
    empty("select i,(select native_total(j + 5) from range(1) t(j) where t.j=o.i) as n "
          "from range(2) o(i) order by i", [(0, 5), (1, 0)])
    run("select native_sub(1)", error="no overload of native_sub")
    run("select native_total(distinct i) from range(2) t(i)", error="takes no DISTINCT")
    run("select native_total(i) over () from range(2) t(i)", error="isn't a window function")
    overloaded = cli(binary, f"{path}=overload", lifecycle=("native",))
    overloaded("select typeof(native_sub(1::integer, 2::integer)) as n, "
               "typeof(native_sub(1::bigint, 2::integer)) as b", [("INTEGER", "BIGINT")])
    overloaded("select native_sub(null, null)", error="ambiguous call to native_sub")
    for kind, error in [
        ("text", "invalid UTF-8"), ("int", "out-of-range INTEGER"),
        ("bool", "invalid BOOLEAN"), ("validity", "invalid extension result validity"),
    ]:
        cli(binary, f"{path}=malformed-{kind}", lifecycle=("native",))("select native_shift(0::bigint)", error=error)
    for config, error in [
        ("abi", "unsupported extension ABI"), ("size", "invalid extension descriptor size"),
        ("scalar", "missing scalar callback"), ("combine", "missing combine callback"),
        ("badtype", "unsupported extension type"), ("collision", "duplicate"),
        ("builtin", "built-in"), ("unknown", "unknown native config"),
    ]:
        compatible = config not in ("abi", "size", "unknown")
        result = cli(binary, f"{path}={config}", lifecycle=("native",) if compatible else ())(
            "select 1", error=error)
        if not compatible and "native close:" in result.stderr:
            raise AssertionError(f"shut down an invalid descriptor for {config}")


def blood_checks(binary, path):
    run = cli(binary, f"{path}=Hello ")
    run("select blood_greet('world')", [("Hello world",)])
    run("select blood_square(3::bigint), blood_square(null::bigint)", [(9, None)])
    run("select blood_sum_squares(i) from range(9000) t(i)", [(sum(i*i for i in range(9000)),)])
    run("select blood_sum_squares(i) from range(0) t(i)", [(None,)])
    run("select blood_square(-1::bigint)", error="expected a nonnegative argument")


def main():
    from native_abi import checks as abi_checks
    from native_sql import native_sql_checks
    from parallel import checks as parallel_checks
    from geo import checks as geo_checks
    from any import checks as any_checks
    from host_query import checks as host_checks
    from native_copy import checks as native_copy_checks
    from native_macros import checks as native_macro_checks
    from tables import checks as table_checks, lifecycle
    from nested import checks as nested_checks
    from lateral import checks as lateral_checks
    from review import checks as review_checks
    from metadata import checks as metadata_checks
    from nested_budget import checks as budget_checks
    from rich_types import checks as type_checks

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", nargs="?", type=Path)
    parser.add_argument("duckdb_include", nargs="?", type=Path)
    parser.add_argument("--blood", type=Path)
    parser.add_argument("--cpp", type=Path, help="also test mixed C v2 and C++ dependencies")
    args = parser.parse_args()
    if args.cpp and not args.bridge:
        parser.error("--cpp also requires the C v2 adapter and headers")
    if bool(args.bridge) != bool(args.duckdb_include):
        parser.error("supply both the DuckDB adapter and its include directory")
    binary = args.iceblood
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp).resolve()
        native = folder / ("native.dylib" if sys.platform == "darwin" else "native.so")
        build("native.c", HERE.parents[1] / "include", native)
        native_checks(binary, native)
        abi_checks(binary, native)
        native_sql_checks(binary, native)
        print("ok Iceblood C ABI and SQL", flush=True)
        for name, checks in [("types", type_checks), ("tables", table_checks),
                             ("nested", nested_checks), ("parallel", parallel_checks),
                             ("geo", geo_checks), ("any", any_checks), ("host_query", host_checks),
                             ("native_copy", native_copy_checks), ("native_macros", native_macro_checks)]:
            library = folder / (name + native.suffix)
            build(name + ".c", HERE.parents[1] / "include", library)
            checks(binary, library)
            if name == "tables":
                both = cli(binary, native, library, lifecycle=("native", "tables"))
                for op in ("in", ">= any"):
                    lifecycle(both(f"select native_next() {op} (select i from native_rows(t.n)) as ok, "
                                   "native_next() as x from (values (3)) t(n)", [(True, 2)]), 1, 2, 1)
                # The aggregate over the right side must leave the scalar under CASE or TRY.
                for expr, first in [("case when n=3 then {} else false end", False), ("try({})", None)]:
                    for op, last in [(">= any", False), ("= all", False), ("<> any", True)]:
                        guarded = expr.format(f"native_shift(n-125) {op}(select i from native_rows(t.n))")
                        lifecycle(both(f"select n, {guarded} as r from (values(2),(3)) t(n) order by n",
                                       [(2, first), (3, last)]), 2, 4, 2)
                lateral_checks(binary, library)
                review_checks(binary, library)
                metadata_checks(binary, library)
            if name == "nested":
                budget_checks(binary, library)
            if name == "native_macros":
                both = cli(binary, native, f"{library}=conflicts", lifecycle=("native",))
                both("select native_shift(8) as a, native_macros.native_shift(8) as b, "
                     "native_macros.native_shift(8, 23) as c", [(10, 18, 31)])
                both("select native_shift(8, 23)", error="no overload of native_shift")
            print(f"ok native {name}", flush=True)
        if args.blood:
            from sdk import sdk_checks
            from table_sdk import checks as blood_tables
            from nested_sdk import checks as blood_nested

            blood = args.blood.resolve()
            blood_checks(binary, blood)
            sdk_checks(binary, blood, cli)
            blood_tables(binary, blood)
            blood_nested(binary, blood)
            both = cli(binary, native, blood, lifecycle=("native",))
            both("select native_total(blood_square(i)) as a, blood_sum_squares(native_sub(i, 1)) as b "
                 "from range(9001) t(i)", [(sum(i*i for i in range(9001)), sum((i-1)**2 for i in range(9001)))])
            print("ok Blood SDK", flush=True)
        if not args.bridge:
            return

        import duckdb

        fixture = folder / "fixture.duckdb_extension"
        with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
            build("fixture.c", args.duckdb_include, fixture)
            platform = db.execute("pragma platform").fetchone()[0]
            wrong = folder / "wrong.duckdb_extension"
            wrong.write_bytes(fixture.read_bytes())
            package(wrong, platform, "v2.0.0")
            package(fixture, platform)
            db.execute("load '" + str(fixture).replace("'", "''") + "'")
            common(reference(db), "duck")
            vectors(reference(db))
            print("ok DuckDB reference", flush=True)
        bridge = args.bridge.resolve()
        run = cli(binary, f"{bridge}={fixture}", lifecycle=("duck",))
        common(run, "duck")
        vectors(run)
        cli(binary, f"{bridge}={wrong}")("select 1", error="expected DuckDB v2.0.1")
        cli(binary, fixture)("select 1", error="missing iceblood_extension_init_v1")
        cli(binary, f"{native}=duck", f"{bridge}={fixture}", lifecycle=("native", "duck"))(
            "select 1", error="duplicate extension function duck_shift")
        cli(binary, native, f"{bridge}={fixture}", lifecycle=("native", "duck"))(
            "select native_total(duck_shift(i)) from range(5) t(i)", [(15,)])
        print("ok DuckDB adapter", flush=True)

        from duck_callbacks import checks as callbacks_checks
        from duck_config import checks as config_checks
        from duck_files import checks as files_checks
        from duck_copy import checks as copy_checks
        from duck_arrow_v2 import checks as arrow_checks
        from duck_nested_v2 import checks as nested_checks
        from duck_table_v2 import checks as table_checks

        arrow_checks(binary, bridge, args.duckdb_include, folder)
        nested_checks(binary, bridge, args.duckdb_include, folder)
        from geo_v2 import checks as geo_v2_checks
        geo_v2_checks(binary, bridge, args.duckdb_include, folder)
        callbacks_checks(binary, bridge, args.duckdb_include, folder)
        config_checks(binary, bridge, args.duckdb_include, folder)
        files_checks(binary, bridge, args.duckdb_include, folder)
        copy_checks(binary, bridge, args.duckdb_include, folder)
        table_checks(binary, bridge, args.duckdb_include, folder)
        if args.cpp:
            from cpp_mixed import mixed_checks
            mixed_checks(binary, args.cpp.resolve(), bridge, folder)


if __name__ == "__main__":
    main()
