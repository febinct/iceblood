"""Observe actual operator batches through an unchanged duckdb_query_flow package."""

import sys

from host_query import script


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"

    def observe(sql, expected, metric="max(row_count) as id"):
        script(binary, plugin, [
            "set query_flow_track_bytes=true",
            "set query_flow_mode='tap'",
            sql,
            "set query_flow_mode='off'",
            f"select {metric} from query_flow_edge_frames()",
        ], expected)

    # Read counters from the package after closing the observed statement.
    observe("select sum(i) as id from range(3001) r(i)",
            [(4501500,), (3001, 2, 24008)], "max(row_count) as id, max(chunk_count) as chunks, max(byte_count) as bytes")
    observe("select i+1 as id from range(5) r(i) where i > 2 order by 1 desc limit 1", [(5,), (5,)])
    observe("select 42 as id from (values (1),(2)) t(i)", [(42,), (42,), (2,)])
    observe("select a.i+1 as id from range(3) a(i) join range(3) b(i) on a.i=b.i order by 1",
            [(1,), (2,), (3,), (3,)])
    observe("select a.i+1 as id, b.i+2 as n from (values (1),(2)) a(i) "
            "join (values (2),(3)) b(i) on a.i=b.i", [(3, 4), (2,)])
    observe("select a.i+1 as id, b.i+2 as n from (values (1),(2)) a(i) "
            "left join (values (2),(3)) b(i) on a.i=b.i order by 1", [(2, None), (3, 4), (2,)])
    observe("with q as materialized (select i from range(3) r(i)) select i+1 as id from q order by 1",
            [(1,), (2,), (3,), (3,)])
    observe("select 1+(select 2) as id", [(3,), (1,)])


if __name__ == "__main__":
    checks(*sys.argv[1:])
