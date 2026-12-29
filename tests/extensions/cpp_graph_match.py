"""Bind GRAPH_TABLE over the persisted graph and current relation contents."""

import argparse
import subprocess
import tempfile
from pathlib import Path

from host_query import script


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    grammar = "set active_grammar_extensions=['duckpgq']"
    with tempfile.TemporaryDirectory() as folder:
        def run(statements, expected, error=None):
            return script(binary, plugin, [grammar, *statements], expected,
                          options=("--folder", folder), error=error)

        run([
            "create table person(k int, name varchar)",
            "insert into person values (11,'A'),(12,'B'),(13,'C'),(14,'D'),(15,'E')",
            "create table knows(src int, dst int, cost int)",
            "insert into knows values (11,12,4),(12,13,2),(13,11,9),(13,14,1),(11,12,7)",
            "create property graph pg vertex tables (person label person) "
            "edge tables (knows source key(src) references person(k) "
            "destination key(dst) references person(k) properties(cost) label knows)",
        ], [])

        # Each invocation reopens the catalog. Parallel edges survive a
        # fixed hop and a shared variable is bound to one vertex.
        run([
            "from graph_table(pg match (a:person where a.k=11)-[e:knows]->(b:person) "
            "columns(b.k as id, e.cost)) order by cost",
            "from graph_table(pg match (a:person)<-[e:knows]-(b:person) "
            "where a.k=11 columns(b.k as id))",
            "from graph_table(pg match (a:person)-[e:knows]-(b:person) "
            "where a.k=11 columns(b.k as id, e.cost)) order by cost",
            "select id from graph_table(pg match (a:person)-[e:knows]->(b:person), "
            "(b)-[f:knows]->(c:person) where a.k=11 and e.cost<5 columns(c.k as id)) t",
            "select 'graph_table(pg match' as id",
        ], [(12, 4), (12, 7), (13,), (12, 4), (12, 7), (13, 9), (13,), ("graph_table(pg match",)])

        run([
            "from graph_table(pg match (a:person)-[e:knows where e.cost<4]->?(b:person) "
            "columns(a.k as id, b.k, e.cost)) order by id",
        ], [(11, None, None), (12, 13, 2), (13, 14, 1), (14, None, None), (15, None, None)])

        run([
            "prepare mark as from graph_table(pg match (a:person where a.k=?) columns(? as id))",
            "execute mark(11, 90)",
            "prepare named_match as from graph_table(pg match (a:person where a.k=$wanted) columns($result as id))",
            "execute named_match(12, 91)",
            "execute named_match(result := 92, wanted := 13)",
            "prepare optional_mark as from graph_table(pg match (a:person)-[e:knows]->?(b:person) "
            "where a.k=? columns(? as id, b.k))",
            "execute optional_mark(15, 93)",
            "from graph_table(pg match (a:person)-[e:knows]->(b:person) "
            "where a.k=11 columns(a.ROWID as id, e.RowId as edge_id)) order by edge_id",
            "select k as id, name from graph_table(pg match (a:person)-[]->() columns(*)) order by id",
        ], [(90,), (91,), (92,), (93, None), (0, 0), (0, 4), (11, "A"), (11, "A"), (12, "B"), (13, "C"), (13, "C")])

        run(["from graph_table(pg match (a:person where a.k=11) "
             "columns(contains(to_json(a)::varchar, '__pgq_id') as id, a as value))"],
            [(False, "{'k': 11, 'name': A}")])
        run(["from graph_table(pg match any shortest (a:person)-[k:knows where e.src=11]->+(b:person) "
             "columns(b.k as id))"], [], error="src")

        def walk(quantifier, projection="path_length(p)", predicate="a.k=11"):
            return ("from graph_table(pg match p = any shortest (a:person)-[e:knows]->"
                    f"{quantifier}(b:person) where {predicate} columns(b.k as id, {projection})) order by id")

        run([
            walk("+"), walk("{2,4}"), walk("*"), walk("{1,2}"),
            walk("+", "vertices(p) as v, edges(p) as e, element_id(p) as ids", "a.k=11 and b.k=14"),
            walk("*", predicate="a.k=15"),
        ], [
            (11, 3), (12, 1), (13, 2), (14, 3),
            (11, 3), (12, 4), (13, 2), (14, 3),
            (11, 0), (12, 1), (13, 2), (14, 3),
            (12, 1), (13, 2),
            (14, '[0, 1, 2, 3]', '[0, 1, 3]', '[0, 0, 1, 1, 2, 3, 3]'),
            (15, 0),
        ])
        # Grammar selection is local. The same table expression must
        # also work inside EXPLAIN and COPY without changing the path.
        run(["reset active_grammar_extensions", walk("+")], [], error="match")
        target = str(Path(folder, "paths.parquet")).replace("'", "''")
        query = walk("{1,2}", "path_length(p) as hops")
        plan = subprocess.run([binary, "--no-init", "--workers", "1", "--mode", "json",
                               "--extension", plugin, "--folder", folder, grammar + "; explain " + query],
                              check=True, capture_output=True, text=True, timeout=30)
        assert plan.stdout.strip(), plan.stderr
        run([f"copy (select * {query}) to '{target}' (format parquet)",
             f"select id,hops from read_parquet('{target}') order by id"], [(12, 1), (13, 2)])
        run(["insert into knows values (11,14,5)", walk("+", predicate="a.k=11 and b.k=14")], [(14, 1)])
        for pattern, error in [
            ("(a:missing) columns(a.k)", "no matching graph table"),
            ("(a:person)-[e:knows]->+(b:person)", "unbounded WALK"),
            ("(a:person)-[e:knows]->{4,2}(b:person)", "invalid graph path length"),
            ("(a:person) columns(a.__pgq_id)", "reserved GRAPH_TABLE identifier"),
            ("(a:person)-[e:knows]->(b:person) columns(e.src)", "src"),
        ]:
            run([f"from graph_table(pg match {pattern})"], [], error=error)
        run([
            "insert into knows values (14,14,8)",
            "from graph_table(pg match (a:person)-[e:knows]-(a) columns(e.cost as id))",
            "create table school(k int)", "insert into school values (11)",
            "create table attends(src int, dst int)", "insert into attends values (11,11)",
            "create property graph multiple vertex tables(person, school) edge tables("
            "knows source key(src) references person(k) destination key(dst) references person(k), "
            "attends source key(src) references person(k) destination key(dst) references school(k))",
            "from graph_table(multiple match (a:person)-[]->(b:school) columns(a.k as id))",
            "from graph_table(multiple match (a:person)-[s:attends]->{0,0}(b:school) columns(a.k as id))",
            "from graph_table(multiple match (person)-[knows]->(b:person) where b.k=11 columns(person.k as id))",
        ], [(8,), (11,), (13,)])
        run(["from graph_table(multiple match ()-[s:attends]->(b:school) columns(b.k as id))"],
            [], error="ambiguous graph label")
        run(["insert into person values (12,'B2')",
             "from graph_table(pg match (a:person)-[e:knows]->(b:person) "
             "where e.cost=4 columns(b.name as id)) order by id"], [("B",), ("B2",)])
        run([walk("+")], [], error="Non-existent/non-unique vertices")
        run(["prepare graph_stmt as from graph_table(pg match (a:person) columns(a.k as id))",
             "drop property graph pg", "execute graph_stmt"], [], error="does not exist")
    print("ok DuckPGQ graph patterns, directed and undirected walks, shortest paths and reopen", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("package", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    checks(args.iceblood, args.bridge, args.package)
