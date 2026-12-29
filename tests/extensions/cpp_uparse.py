"""Drive parser registration, planning, overrides and grammar callbacks through the worker."""

import sys
from pathlib import Path
from tempfile import TemporaryDirectory

from check import cli
from check_cpp import build, package
from cpp_preobserve import check_observer
from host_query import script


def checks(run):
    run("SELECT 7", [(7,)])
    run("YieldNum /* ignore */ As \"a\" 'B''c' 40", [(42,)])
    run("YieldNum As \"a\" 'B''c' 0", error="NOTHING results are unsupported")
    run("YieldNum As \"a\" 'B''c' 1", error="CHANGED_ROWS results are unsupported")
    run("plan_error", error="missing parse data")
    run("claim_all", error="consumed too many tokens")
    run("claim_one trailing", error="unconsumed tokens")
    run("fail_here x", error="bad extension argument")
    run("select * from __ib_statement_syntaxfixture(1::bigint)", error="expired parser extension")
    run("set allow_parser_override_extension='fallback'; magic", [(43,)])
    run("set allow_parser_override_extension='fallback'; SELECT 7", [(7,)])
    run("set allow_parser_override_extension='strict'; SELECT 7", error="rejected by override")
    run("set allow_parser_override_extension='invalid'", error="DEFAULT, FALLBACK or STRICT")
    run("set current_dialect='alternate'; dialect_magic", [(43,)])
    run("set current_dialect='other'", error="SQL dialect is not installed")
    prefix = "set active_grammar_extensions=['stages']; "
    run(prefix + "select 21 as x |> where x > 1 |> select x*2 as answer", [(42,)])
    run(prefix + "select '|>' as x |> select x", [("|>",)])
    run(prefix + "with q as (select 2 as n |> select n + 1 as m) select m from q |> select m * 14", [(42,)])
    run(prefix + "select (select 3 as n |> select n * 14) as id, '|>' as symbol", [(42, "|>")])
    run(prefix + "select * from (select 1 as n |> ) t", error="missing query pipeline stage")
    run(prefix + "select 1 |>", error="missing query pipeline stage")
    run("set active_grammar_extensions=['missing']", error="unknown grammar extension")


def pipeline_checks(run, directory, grammar="extended"):
    prefix = f"set active_grammar_extensions=['{grammar}']; "
    run(prefix + "select 2 as a, 3 as b |> set a=b, b=greatest(a, 1) |> select a,b", [(3, 2)])
    run(prefix + 'select 6 as "a,b", 7 as b |> extend "a,b" * b as answer, 0 as unused '
        '|> drop "a,b", unused |> rename answer as "result!", b factor |> select "result!", factor', [(42, 7)])
    run(prefix + "select * from (| select 7 as n |> extend n*6 as y |) q |> select y", [(42,)])
    run(prefix + "| select 40 as n |> as l join (select 2 as n) r on l.n > r.n select l.n+r.n |", [(42,)])
    run(prefix + "select 1 as n |> cross join (select 42 as x) r |> select x", [(42,)])
    run(prefix + "select 1 as n |> union all select 1 |> distinct", [(1,)])
    run(prefix + "from range(4) t(i) |> order by i desc offset 1 |> fetch first 1 row only", [(2,)])
    run(prefix + "from range(4) t(i) |> select i % 2 as k, sum(i) as n group by i % 2 having sum(i) > 2", [(1, 4)])
    run(prefix + "from range(4) t(i) |> qualify row_number() over (order by i) = 2", [(1,)])
    run(prefix + "select 'k' as label, 42 as n |> pivot (sum(n) for label in ('k'))", [(42,)])
    run(prefix + "select 2 as a, 40 as b |> unpivot (v for n in (a, b)) |> select sum(v)", [(42,)])
    run(prefix + "select 1 as n |> intersect select 1 |> except select 2", [(1,)])
    run(prefix + "from range(3) t(i) |> extend row_number() over w as rn window w as (order by i) "
        "|> where rn=2 |> select i", [(1,)])
    run(prefix + "from range(3) t(i) |> using sample 1 rows |> select count(*)", [(1,)])
    run(prefix + "from range(3) t(i) |> tablesample reservoir(2 rows) |> select count(*)", [(2,)])
    run(prefix + "from range(6) t(i) |> select i where i>=0 tablesample 2 rows |> select count(*)", [(2,)])
    run(prefix + "select 40 as n |> as q(k) |> extend q.k + 2 as m |> select q.m", [(42,)])
    run(prefix + "select 40 as n |> as a |> as b select b.n + 2", [(42,)])
    run(prefix + "with q(n) as (select 21), r as (from q) from r |> as s join q on s.n=q.n select s.n+q.n", [(42,)])
    run(prefix + "select 40 as n |> , (select 2 as m) r select n+m", [(42,)])
    run(prefix + "prepare piped as select ? as n |> select n*?; execute piped(21,2)", [(42,)])
    run(prefix + "select 1 as a |> set a =", error="invalid set pipeline stage")
    run(prefix + "select 1 as a |> rename a as", error="invalid rename pipeline stage")
    run(prefix + "select 1 as a |> drop b", error="EXCLUDE names b")
    target = directory / "pipeline.csv"
    run(prefix + f"select 1 |> to '{target}' |> select 2", error="final stage")
    run(prefix + f"select (select 1 |> copy to '{target}')", error="top-level pipeline")
    run(prefix + f"select 1 |> to ('{target}') trailing", error="end of the pipeline")
    run(prefix + f"select 1 |> copy to '{target}' |> to '{target}'", error="final stage")
    if target.exists():
        raise AssertionError("invalid pipeline wrote a file")
    for sql in (
        f"select 21 as n |> set n = 2*n |> to '{target}' (format csv, header true)",
        f'| select 42 as n |> copy to "{target}" csv header |',
        f"select 42 as n |> to ('{target.parent}/' || 'pipeline.csv') with (format csv, header true)",
        f"prepare piped as select ? as n |> set n=2*n |> to ? (format csv, header ?); execute piped(21,'{target}',true)",
    ):
        run(prefix + sql, [(1,)])
        if target.read_text().splitlines() != ["n", "42"]:
            raise AssertionError(target.read_text())
        target.unlink()


def grammar_checks(run):
    both = "set active_grammar_extensions=['strict_casts','try_casts']; "
    run(both + "select CONVERT_TO('42' as integer) as n, maybe_cast('bad' as integer) as m", [(42, None)])
    run(both + 'select "convert_to"(42 as varchar)', error="`)` should be")
    run(both + "reset active_grammar_extensions; select convert_to(42 as varchar)", error="`)` should be")
    run(both + "select convert_to(maybe_cast('7' as integer) * 6 as bigint)", [(42,)])
    run(both + "select 'convert_to(x as text)' as literal, convert_to('é' as varchar) as x",
        [("convert_to(x as text)", "é")])
    run("set active_grammar_extensions=['strict_casts','conflict']", error="conflicting grammar keyword")
    run("set active_grammar_extensions=['unknown']", error="unknown grammar extension")
    run("set active_grammar_extensions=['cursor']; select positioned(42 as varchar)", [("42",)])
    run("set active_grammar_extensions=['absent']", error="unknown grammar extension")
    run("set active_grammar_extensions=['recursive']", error="unknown grammar extension")
    phrases = "set active_grammar_extensions=['phrases','try_casts']; "
    run(phrases + "select NEW type OF('42' as int), change value(maybe_cast('oops' as int) as int)", [(42, None)])
    run(phrases + "select old type('42' as int)", error="found `(` where the end of the statement should be")
    run(phrases + "select change type(42 as varchar), 'new type of(1 as varchar)'", [("42", "new type of(1 as varchar)")])
    run("set current_dialect='unsupported'", error="dialect changes require")
    dialect = "set current_dialect='alternate'; "
    run(dialect + "select coerce('42' as integer) as n, safe_coerce('bad' as int) as m", [(42, None)])
    run(both + dialect + "reset current_dialect; select convert_to('42' as integer)", [(42,)])
    run(dialect + "select convert strictly('42' as integer)", [(42,)])
    run(dialect + "select obsolete('42' as integer)", error="`)` should be")
    run(dialect + "select 17 as coerce", [(17,)])


def multiple(binary, bridge, fixture, second):
    first_plugin = f"{bridge}={fixture}"
    next_plugin = f"{bridge}={second}"
    run = cli(binary, first_plugin, next_plugin)
    run("select count(*) from duckdb_settings() where name in "
        "('allow_parser_override_extension', 'current_dialect', 'active_grammar_extensions')", [(3,)])
    run("set allow_parser_override_extension='strict'; SELECT 7", [(43,)])
    run("set allow_parser_override_extension='strict'; SELECT 8", error="rejected by override")
    run("set current_dialect='second_dialect'; dialect_magic", [(43,)])
    run("set active_grammar_extensions=['second_stages']; select 4 as x |> select x+5", [(9,)])
    run("set active_grammar_extensions=['stages','second_stages']", error="spanning multiple workers")
    for plugin, options in [(next_plugin, ("--extension", first_plugin)), (f"{first_plugin};{second}", ())]:
        script(binary, plugin, [
            "next_num", "YieldNum As \"a\" 'B''c' 40", "next_num",
            "set global allow_parser_override_extension='strict'",
            "set session allow_parser_override_extension='fallback'", "SELECT 8 AS id",
            "reset session allow_parser_override_extension", "second_magic",
            "reset global allow_parser_override_extension",
            "select current_setting('allow_parser_override_extension') as id",
        ], [(51,), (42,), (52,), (8,), (43,), ("DEFAULT",)], options=options)


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        binary = Path(tmp).resolve() / "syntaxfixture.so"
        build(binary, "cpp_syntax_fixture.cpp")
        grammar = binary.with_name("grammarfixture.so")
        build(grammar, "cpp_grammar_fixture.cpp")
        for patch in (0, 1):
            fixture = binary.with_name("syntaxfixture.duckdb_extension")
            fixture.write_bytes(binary.read_bytes())
            package(fixture, version=f"v2.0.{patch}")
            bridge = Path(sys.argv[2]).resolve()
            checks(cli(sys.argv[1], f"{bridge}={fixture}"))
            pipeline_checks(cli(sys.argv[1], f"{bridge}={fixture}"), Path(tmp))
            imported = binary.with_name("grammarfixture.duckdb_extension")
            imported.write_bytes(grammar.read_bytes())
            package(imported, version=f"v2.0.{patch}")
            grammar_checks(cli(sys.argv[1], f"{bridge}={imported}"))
            second = binary.with_name("syntaxsecond.duckdb_extension")
            second.write_bytes(fixture.read_bytes())
            multiple(sys.argv[1], bridge, fixture, second)
        check_observer(sys.argv[1], bridge, grammar)
