"""Run macro registration and expansion through the native dispatch queue."""

import sys
import tempfile
from pathlib import Path

from check import cli


def checks(binary, library):
    run = cli(binary, library)
    result = run("select m_add(v, extra := 2) as a, m_multi() as b, m_multi(v, 3) as c "
                 "from m_add(3) order by v", [(7, "a;b", 15), (8, "a;b", 18), (9, "a;b", 21)])
    assert "partial:" not in result.stderr, result.stderr
    run("select y from 選択('y')", [(42,)])
    run("select x from 選択('x')", [(41,)])
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder, "values.json")
        path.write_text('{"v":42}\n')
        escaped = str(path).replace("'", "''")
        run(f"select v, filename from m_read('{escaped}')", [(42, str(path))])
    for arg in ("(7)", "(t.x = 7)", "(x <> 7)"):
        run(f"select * from m_read(path := 'x', {arg})", error="a value without a name")
    run("select count(table_name) from m_select_names('information_schema.tables', ['table_name'])", [(0,)])
    run("""select "a""b" from m_quoted('a"b')""", [(42,)])
    run("select * from m_quoted(random()::varchar)", error="query takes a constant text")
    run("select typeof(m_multi(1, 2))", [("BIGINT",)])
    run("prepare q as select m_add(m_add(?)); execute q(32)", [(42,)])
    run("select m_cycle()", error="calls itself without an end")
    run("select m_multi(3)", error="don't fit the macro")
    run("select m_add_system(37)", [(42,)])
    run("create macro m_add(n) as n - 1; select m_add(42) as a, m_add_system(37) as b, "
        "system.main.m_add(38) as c", [(41, 42, 43)])
    run("create macro m_add(n) as n - 1; drop macro m_add; select m_add(37)", [(42,)])
    run("drop macro m_add", error="there is no macro called m_add")

    qualified = cli(binary, f"{library}=conflicts")
    result = qualified("select outer_add(n) as a, native_macros.outer_add(n) as b from outer_add()", [(18, 24)])
    assert "partial:" not in result.stderr, result.stderr
    qualified("select upper('x') as a, read_blob(n) as b from upper()", [("X", 102)])
    qualified("select abs(-3) as a, native_macros.abs(-3) as b", [(3, 2)])
    qualified("select schema_name, function_type, extension_name, internal, database_name "
              "from duckdb_functions() where function_name='outer_add' order by function_type",
              [("native_macros", "macro", "native_macros", True, "system"),
               ("main", "scalar", "native_macros", True, "system"),
               ("main", "table_macro", "native_macros", True, "system")])
    qualified("select len(parameters) as n, parameter_types[1] as t, return_type, stability, has_side_effects "
              "from duckdb_functions() where function_name='native_shift' order by n",
              [(1, "BIGINT", "BIGINT", "CONSISTENT", False), (2, "BIGINT", "BIGINT", "CONSISTENT", False)])
    run("create temp macro m_add(n) as n - 1; select function_type, database_name, internal, extension_name "
        "from duckdb_functions() where function_name='m_add' order by function_type",
        [("macro", "temp", False, None), ("table_macro", "system", True, "native_macros")])

    bad = cli(binary, f"{library}=malformed")
    result = bad("select m_ok() as a, m_last() as b, abs(-5) as c, getvariable('bad') as d",
                 [(7, 11, 5, None)])
    assert result.stderr.count("partial:") == 7, result.stderr
    for reason in ("expected one CREATE MACRO", "duplicate extension macro m_ok",
                   "conflicts with a built-in", "invalid extension macro name", "invalid macro at byte"):
        assert reason in result.stderr, result.stderr


if __name__ == "__main__":
    checks(*sys.argv[1:])
