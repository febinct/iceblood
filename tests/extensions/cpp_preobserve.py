"""Exercise pre-bind observers through the worker, reusing the grammar fixture."""

from check import cli
from check_cpp import package


def check_observer(iceblood, bridge, grammar):
    observer = grammar.with_name("preobserve.duckdb_extension")
    observer.write_bytes(grammar.read_bytes())
    package(observer, version="v2.0.1")
    run = cli(iceblood, f"{bridge}={observer}")
    run("""select /* projection */ t."unbound" as observe, 'a''b' from main."unknown" as t""",
        error="observed unbound column")
    run("select 42 as mutate", error="unsupported C++ pre-bind statement rewrite")
    run("select 42 as observe where true", error="invalid pre-bind tree")
    run("select 7, true, null, -2.5", [(7, True, None, -2.5)])
    run("select abs(t.i + 1) as nested from range(3) t(i) where t.i > 0 order by 1 limit 1",
        error="observed nested query")
    run("select abs(t.i + 1) as alter_arg from range(3) t(i) where t.i > 0 order by 1 limit 1",
        error="unsupported C++ pre-bind statement rewrite")
    run("select abs(t.i + 1) as n from range(3) t(i) where t.i > 0 order by 1 limit 1", [(2,)])
    run("with x as (select 1 as n) select * from x union all select 2 order by 1", [(1,), (2,)])
    run("select count(*) from (select i from range(4) t(i) where i < 2) u", [(2,)])
    frame = ("with x(i) as (select * from range(3)) "
             "select sum(i order by i) filter (where i >= 0) over w as {} from x "
             "window base as (partition by i % 2), "
             "w as (base order by i desc rows between 1 preceding and current row exclude ties) "
             "qualify row_number() over base > 0")
    run(frame.format("window_frame"), error="observed named window")
    run(frame.format("alter_frame"), error="unsupported C++ pre-bind statement rewrite")
    run("with x(i) as (select * from range(3)) select i, sum(i) over w as s from x "
        "window w as (order by i rows between 1 preceding and current row) order by i",
        [(0, 0), (1, 1), (2, 3)])
    run("select ? + ? as params", error="observed parameters")
    run("select $1 + $2 as alter_param", error="unsupported C++ pre-bind statement rewrite")
    run("with recursive x(i) as (select 1 union all select i+1 from x where i<3) "
        "select list_transform([i, i+1], lambda x: x+1) as recursive_expr from x",
        error="observed recursive lambda")
