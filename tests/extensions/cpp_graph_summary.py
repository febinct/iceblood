"""Summarize persisted graphs through the signed DuckPGQ package."""

import argparse
import json
import tempfile
from pathlib import Path

from host_query import script


ENABLE = "set active_grammar_extensions=['duckpgq']"
COLUMNS = [
    "table_name", "is_vertex_table", "source_table", "destination_table",
    "vertex_count", "edge_count", "unique_source_count", "unique_destination_count",
    "isolated_sources", "isolated_destinations",
    *(f"{metric}_{side}_degree" for side in ("in", "out")
      for metric in ("avg", "min", "max", "q25", "q50", "q75")),
]


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    with tempfile.TemporaryDirectory() as folder:
        def run(statements, expected, error=None):
            return script(binary, plugin, statements, expected, options=("--folder", folder), error=error)

        run([
            ENABLE, "create schema net",
            'create table net."select"("from" int, city varchar)',
            '''insert into net."select" values (1,'a'),(2,'b'),(3,'c'),(4,'d'),(null,'e')''',
            "create table goods(item int)", "insert into goods values (1),(2),(3),(4)",
            'create table "group"("source key" int,"destination key" int)',
            'insert into "group" values (1,2),(1,2),(1,2),(2,2),(3,1),(3,null),(null,null),(null,1)',
            "create table follows(s int,d int)",
            'create property graph net.shopping vertex tables (net."select" label Person, goods label Product) '
            'edge tables ("group" source key("source key") references net."select"("from") '
            'destination key("destination key") references goods(item) label Bought, '
            'follows source key(s) references net."select"("from") '
            'destination key(d) references net."select"("from") label Likes)',
            'create property graph "Single graph" vertex tables (goods no properties)',
        ], [])

        # Stock DuckPGQ includes the NULL group in the degree distribution,
        # excludes it from distinct counts and does not count a NULL PK as isolated.
        expected = [
            ("select", True, None, None, 5, *([None] * 17)),
            ("goods", True, None, None, 4, *([None] * 17)),
            ("group", False, "select", "goods", None, 8, 3, 2, 1, 2, 8 / 3, 2, 4, 2, 2, 4, 2.0, 1, 3, 2, 2, 2),
            ("follows", False, "select", "select", None, 0, 0, 0, 4, 4, *([None] * 12)),
        ]
        for statements in ([ENABLE, "summarize property graph net.shopping"],
                           ["from summarize_property_graph(net.shopping)"]):
            result = run(statements, [])
            rows = [row for row in map(json.loads, result.stdout.splitlines()) if "table_name" in row]
            assert rows and all(list(row) == COLUMNS for row in rows), rows
            assert sorted(tuple(row.values()) for row in rows) == sorted(expected), rows

        run([
            ENABLE,
            "select table_name as id, edge_count, isolated_sources, isolated_destinations "
            "from (summarize /* x */ property graph net.shopping) where not is_vertex_table order by 1",
            'select vertex_count as id, edge_count, source_table from (SUMMARIZE PROPERTY GRAPH "Single graph")',
            "select '(summarize property graph missing)' as id",
            "select typeof(avg_out_degree) as id, typeof(q50_in_degree) as quartile "
            "from summarize_property_graph('net.shopping') limit 1",
        ], [("follows", 0, 4, 4), ("group", 8, 1, 2), (4, None, None),
            ("(summarize property graph missing)",), ("DOUBLE", "BIGINT")])

        # Rebind the same call against staged rows, then the original snapshot.
        probe = ("select edge_count as id, unique_source_count, isolated_sources, q75_in_degree "
                 "from summarize_property_graph('net.shopping') where table_name='follows'")
        run(["begin", "insert into follows values (1,2),(2,2)", probe, "rollback", probe],
            [(2, 2, 2, 2), (0, 0, 4, None)])

        # DuckPGQ computes summary statistics on the first component of
        # composite keys even when none of the key columns are properties.
        run([
            ENABLE, "create table t(i int, j int)", "insert into t values (1,1),(1,2),(2,1),(3,1)",
            "create table e(a int,b int,c int,d int)", "insert into e values (1,1,1,1),(1,2,2,1)",
            "create property graph composite_graph vertex tables(t no properties) edge tables("
            "e source key(a,b) references t(i,j) destination key(c,d) references t(i,j) no properties)",
            "select unique_source_count as id, unique_destination_count, isolated_sources, isolated_destinations, "
            "avg_in_degree, avg_out_degree from summarize_property_graph(composite_graph) where not is_vertex_table",
        ], [(1, 2, 2, 1, 1.0, 2.0)])
        run(["alter table e rename column a to old_a", "from summarize_property_graph(composite_graph)"],
            [], "column a does not exist")
        run([ENABLE, "summarize property graph missing"], [], "does not exist")
        run(["from summarize_property_graph('missing')"], [], "does not exist")
        run([ENABLE, "select * from (summarize property graph net.shopping extra)"], [],
            "expected ) after SUMMARIZE PROPERTY GRAPH")
    print("ok DuckPGQ property graph summaries", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("package", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    checks(args.iceblood, args.bridge, args.package)
