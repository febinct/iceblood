"""Exercise the signed 2.0.1 DuckPGQ vertex callbacks in one session."""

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
    run("select * from get_csr_e(42)", error="private DuckDB query execution is unsupported")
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
    print("ok DuckPGQ vertex storage, scan, deletion and guards", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("package", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    checks(args.iceblood, args.bridge, args.package)
