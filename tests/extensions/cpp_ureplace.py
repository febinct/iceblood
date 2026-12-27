"""Check worker dispatch, SQL resolution and ownership for C++ replacement scans."""

from check import cli


def checks(binary, bridge, library):
    run = cli(binary, f"{bridge}={library}", lifecycle=("cpp",))
    run("select default_name.i from client_scan order by i", [(0,), (3,)])
    run("select t.k from first_scan as t(k) order by k", [(0,), (1,)])
    run('select * from "Catalog"."Schema"."entry" order by i', [(0,), (7,)])
    run('select * from "Catalog.Schema.entry" order by i', [(0,), (9,)])
    run("with rejected_scan(n) as (select 42) select * from rejected_scan", [(42,)])
    run("select * from declined_scan", error="declined_scan")
    run("select * from rejected_scan", error="C++ scan rejected name")
    run("select * from unsafe_scan", error="invalid replacement scan")
    run("select * from computed_scan", error="constant arguments")
    run("select * from internal_scan", error="there is no extension table function range")
    run("select * from opaque_scan", error="unsupported C++ replacement table modifiers or bind data")
    run("select * from oversized_scan", error="replacement scan exceeds 1 MiB")
    run("set enable_external_access = false; select * from rejected_scan", error="external access is disabled")
