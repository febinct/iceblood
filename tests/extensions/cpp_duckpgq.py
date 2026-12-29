"""Exercise the signed 2.0.1 DuckPGQ CSR callbacks in one session."""

import argparse
import tempfile
from pathlib import Path

from check import cli
from host_query import script


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    run = cli(binary, plugin)
    # DuckPGQ keeps two padding slots before vertex degree data. Inspect
    # actual callback output across new clients, batches and independent ids.
    script(binary, plugin, [
        "select create_csr_vertex(7::integer,3::bigint,0::bigint,1::bigint) as id",
        "select csrv as id from get_csr_v(7)",
        "select create_csr_vertex(7,3,i,2*i) as id from range(3) t(i) order by i",
        "select create_csr_vertex(42,2,1,5) as id",
        "select csrv as id from get_csr_v(7)",
        "select csr_get_w_type(7) as id",
        "select delete_csr(7) as id",
        "select delete_csr(7) as id",
        "select csrv as id from get_csr_v(42)",
        "select sum(create_csr_vertex(9,2050,i,i%7)) as id from range(2050) t(i)",
        "select count(*) as id, sum(csrv) as degrees from get_csr_v(9)",
    ], [
        (1,), (0,), (0,), (1,), (0,), (0,),
        (0,), (2,), (4,), (5,),
        (0,), (0,), (0,), (2,), (4,),
        (0,), (True,), (False,), (0,), (0,), (0,), (5,),
        (6147,), (2052, 6147),
    ])

    script(binary, plugin, [
        "select create_csr_vertex(3,1,0,4) as id",
        "select sum(delete_csr(3)::integer) as id from range(4200)",
        "select delete_csr(3) as id",
    ], [(4,), (4200,), (False,)])
    run("select * from get_csr_v(42)", error="CSR not found")
    run("select create_csr_vertex(7,3,null::bigint,1)", [(None,)])
    run("select create_csr_vertex(i::integer,3,0,1) from range(2) t(i)", error="constant")
    with tempfile.TemporaryDirectory() as folder:
        local = cli(binary, plugin, options=("--folder", folder))
        local("create table __duckpgq_internal(i int); select create_csr_vertex(8,3,0,1)",
              error="persisted DuckPGQ property graphs")
    script(binary, plugin, [
        "create temp view __duckpgq_internal as select 1 as i",
        "attach ':memory:' as aux", "create table aux.__duckpgq_internal(i int)",
        "select create_csr_vertex(8,3,0,1) as id",
    ], [(1,)])
    # The guard on other package entry points must remain in force.
    run("select * from get_csr_ptr(42)", error="private DuckDB query execution is unsupported")
    # A scan has an offset into this CSR even though the worker returns
    # to the dispatch loop between batches. Query failure must release it.
    for expr in ("create_csr_vertex(31,4100,0,csrv)", "delete_csr(31)::bigint"):
        script(binary, plugin, [
            "select create_csr_vertex(31,4100,0,4) as id",
            f"select sum({expr}) from get_csr_v(31)",
            "select sum(csrv) as id from get_csr_v(31)",
            "select delete_csr(31) as id",
        ], [(4,), (4,), (True,)], error="while scanning its vertices")
    # Invalid shapes must be rejected before the signed package writes to
    # its native arrays. Leave the previously populated row unchanged.
    for sql, error in [
        ("select create_csr_vertex(7,4,0,11)", "vertex count changed"),
        ("select create_csr_vertex(7,3,i,11) from range(4) t(i)", "invalid DuckPGQ CSR vertex"),
        ("select create_csr_vertex(7,3,-1,11)", "invalid DuckPGQ CSR vertex"),
        ("select create_csr_vertex(7,3,0,-1)", "invalid DuckPGQ CSR vertex"),
        ("select create_csr_vertex(7,3+i,0,11) from range(2) t(i)", "invalid DuckPGQ CSR vertex"),
        ("select create_csr_vertex(8,2147483647,0,11)", "invalid DuckPGQ CSR vertex count"),
    ]:
        script(binary, plugin, [
            "select create_csr_vertex(7,3,0,6) as id", sql, "select sum(csrv) as id from get_csr_v(7)",
        ], [(6,), (6,)], error=error)
    traversals(binary, plugin)
    edge_guards(binary, plugin)
    print("ok DuckPGQ CSR storage, traversal, scans, deletion and guards", flush=True)


def traversals(binary, plugin):
    # Diamond plus an isolated vertex. The first shortest path by hop count
    # differs from the cheapest path by weight. DuckPGQ interleaves edge
    # and vertex identifiers when returning a path.
    script(binary, plugin, [
        "select sum(create_csr_vertex(0,5,i,case when i=0 then 2 when i in (1,2) then 1 else 0 end)) "
        "as id from range(5)t(i)",
        "select create_csr_edge(0,5,4,4,s,d,e,w::bigint) as id from "
        "(values (0,1,10,3),(0,2,11,1),(1,3,12,4),(2,3,13,2)) t(s,d,e,w)",
        "select csrv as id from get_csr_v(0)",
        "select csre as id from get_csr_e(0)",
        "select csrw as id from get_csr_w(0)",
        "select csr_get_w_type(0) as id",
        "select i as id, iterativelength(0,5,0,i) as hops, iterativelength2(0,5,0,i) as hops2, "
        "reachability(0,false,5,0,i) as found, shortestpath(0,5,0,i) as route, "
        "cheapest_path_length(0,5,0,i) as cost, iterativelengthbounded(0,5,0,i,1,3) as bounded, "
        "shortestpathbounded(0,5,0,i,1,3) as walk from range(5)t(i) order by i",
        "select delete_csr(0) as id",
    ], [
        (4,), (3,), (1,), (4,), (2,),
        (0,), (2,), (3,), (4,), (4,), (4,), (4,),
        (1,), (2,), (3,), (3,), (3,), (1,), (4,), (2,), (1,),
        (0, 0, 0, True, '[0]', 0, None, None),
        (1, 1, 1, True, '[0, 10, 1]', 3, 1, '[0, 10, 1]'),
        (2, 1, 1, True, '[0, 11, 2]', 1, 1, '[0, 11, 2]'),
        (3, 2, 2, True, '[0, 10, 1, 12, 3]', 3, 2, '[0, 10, 1, 12, 3]'),
        (4, None, None, False, None, None, None, None),
        (False,),
    ])
    # Bounded walks can revisit vertices. The signed PageRank algorithm
    # includes both padding slots when computing dangling rank.
    script(binary, plugin, [
        "select sum(create_csr_vertex(0,4,i,1)) as id from range(4)t(i)",
        "select sum(create_csr_edge(0,4,4,4,i,(i+1)%4,10+i)) as id from range(4)t(i)",
        "select shortestpathbounded(0,4,0,0,3,6) as id, "
        "reachability(0,true,4,0,2) as found, local_clustering_coefficient(0,0) as coeff, "
        "weakly_connected_component(0,0) as component, round(pagerank(0,0),6) as pr",
        "select create_csr_vertex(0,2,0,1) as id",
        "select create_csr_edge(0,2,1,1,0,1,99,1.25::double) as id",
        "select csr_get_w_type(0) as id",
        "select csrw as id from get_csr_w(0)",
        "select cheapest_path_length(0,2,0,i) as id from range(2)t(i) order by i",
    ], [(4,), (4,), ('[0, 10, 1, 11, 2, 12, 3, 13, 0]', True, 0.0, 3, 0.232558),
        (1,), (1,), (2,), (1.25,), (0.0,), (1.25,)])
    # Only iterativelength2 and the bidirectional variant accept sparse
    # IDs here. Bidirectional search expands outgoing edges at both ends.
    script(binary, plugin, [
        "select sum(create_csr_vertex(37,3,i,case when i=1 then 2 else 1 end)) as id from range(3)t(i)",
        "select sum(create_csr_edge(37,3,4,4,s,d,e)) as id from "
        "(values (0,1,10),(1,0,11),(1,2,12),(2,1,13)) t(s,d,e)",
        "select iterativelength2(37,3,0,2) as id, iterativelengthbidirectional(37,3,0,2) as hops",
    ], [(4,), (4,), (2, 2)])
    # A constant edge ID still inserts one edge per input row. A constant
    # component argument must read the same isolated vertex on every row.
    script(binary, plugin, [
        "select create_csr_vertex(0,3,0,2) as id",
        "select sum(create_csr_edge(0,3,2,2,0,1,42)) as id from range(2)",
        "select csre as id from get_csr_e(0)",
        "select weakly_connected_component(0,2) as id from range(3)",
    ], [(2,), (2,), (1,), (1,), (2,), (2,), (2,)])
    # Both edge construction and traversal span multiple worker batches.
    # Deletion is deferred to the end of traversal, never to a chunk end.
    script(binary, plugin, [
        "select create_csr_vertex(0,2,0,4100) as id",
        "select sum(create_csr_edge(0,2,4100,4100,0,1,i)) as id from range(4100)t(i)",
        "select sum(csre) as id from get_csr_e(0)",
        "select sum(iterativelength(0,2,0,i%2)) as id from range(4200)t(i)",
        "select delete_csr(0) as id",
    ], [(4100,), (4100,), (4100,), (2100,), (False,)], workers=3)


def edge_guards(binary, plugin):
    vertex = "select create_csr_vertex(0,3,0,2) as id"
    first = "select create_csr_edge(0,3,2,2,0,1,11) as id"
    last = "select create_csr_edge(0,3,2,2,0,2,12) as id"
    for bad, error in [
        ("select create_csr_edge(1,3,2,2,0,1,0)", "CSR not found"),
        ("select create_csr_edge(0,3,1,1,0,1,0)", "degrees exceed"),
        ("select create_csr_edge(0,3,3,3,0,1,0)", "degree sum"),
        ("select create_csr_edge(0,3,2,1,0,1,0)", "edge or dimensions"),
        ("select create_csr_edge(0,3,2,2,0,3,0)", "edge or dimensions"),
        ("select create_csr_edge(0,3,2,2,0,1,0,-1::bigint)", "invalid DuckPGQ CSR weight"),
        ("select create_csr_edge(0,3,2,2,0,1,0,'NaN'::double)", "invalid DuckPGQ CSR weight"),
        ("select create_csr_edge(0,3,2,2,i,1,i) from range(2)t(i)", "source degree exceeded"),
    ]:
        script(binary, plugin, [vertex, bad, first, last, "select sum(csre) as id from get_csr_e(0)"],
               [(2,), (1,), (1,), (3,)], error=error)
    for bad, error in [
        ("select create_csr_vertex(0,3,0,0)", "after edge creation"),
        ("select create_csr_edge(0,3,2,2,0,1,0,1.5::double)", "weight type changed"),
        ("select create_csr_edge(0,3,2,2,0,1,i) from range(2)t(i)", "source degree exceeded"),
        ("select reachability(0,false,3,0,1)", "incomplete DuckPGQ CSR"),
    ]:
        script(binary, plugin, [vertex, first, bad, last, "select csre as id from get_csr_e(0)"],
               [(2,), (1,), (1,), (1,), (2,)], error=error)
    for bad in ["iterativelength(0,4,0,2)", "shortestpath(0,3,0,-1)", "reachability(0,true,3,3,1)"]:
        script(binary, plugin, [vertex, first, last, f"select {bad}", "select delete_csr(0) as id"],
               [(2,), (1,), (1,), (True,)], error="traversal dimensions or endpoints")
    script(binary, plugin, [vertex, first, last, "select iterativelengthbidirectional(0,3,1,2)",
                            "select delete_csr(0) as id"], [(2,), (1,), (1,), (True,)], error="symmetric CSR")
    script(binary, plugin, [
        "select create_csr_vertex(7,2,0,1) as id", "select create_csr_edge(7,2,1,1,0,1,42) as id",
        "select iterativelength(7,2,0,1)", "select iterativelength2(7,2,0,1) as id",
    ], [(1,), (1,), (1,)], error="sparse ids")
    # With no edges even a missed guard cannot allocate a long path.
    script(binary, plugin, [
        "select create_csr_vertex(0,20,0,0) as id",
        "select shortestpathbounded(0,20,0,1,1000000,1000000)",
        "select delete_csr(0) as id",
    ], [(0,), (True,)], error="CSR memory limit exceeded")
    for scan in ("get_csr_e", "get_csr_w"):
        script(binary, plugin, [
            "select create_csr_vertex(0,2,0,4100) as id",
            "select sum(create_csr_edge(0,2,4100,4100,0,1,i,1::bigint)) as id from range(4100)t(i)",
            f"select sum(delete_csr(0)::integer) from {scan}(0)",
            "select sum(csrw) as id from get_csr_w(0)",
            "select delete_csr(0) as id",
        ], [(4100,), (4100,), (4100,), (True,)], error="while scanning")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("package", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    checks(args.iceblood, args.bridge, args.package)
