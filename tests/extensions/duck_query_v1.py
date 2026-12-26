"""Iceblood queries and writes through the stable DuckDB C API."""

from check import build, cli
from host_query import script


def queries(binary, bridge, path):
    plugin = f"{bridge}={path}"
    run = cli(binary, plugin, lifecycle=("v1 SQL",))
    script(binary, plugin, [
        "create temp table source_rows as select i::bigint as n from range(4101) t(i)",
        "select stable_query_total('select nullif(n, 2048) as n from source_rows') as id, "
        "stable_query_total('select n from source_rows where n < 0') as empty",
    ], [(sum(range(4101)) - 2048, 0)])
    run("select stable_query_total(q) from (values (1, 'select 43::bigint as n'), "
        "(2, 'select -9::bigint as n'), (3, null)) t(i, q) order by i", [(43,), (-9,), (None,)])
    run("select stable_query_total('select query_missing_column')", error="there is no column query_missing_column")
    script(binary, plugin, [
        "select i as id, label from v1_writes order by i",
        "begin",
        "select stable_query_total('update v1_writes set i = i + 1 where i = 7; "
        "delete from v1_writes where i = 8') as id",
        "select stable_query_total('select i::bigint as n from v1_writes') as id",
        "rollback",
        "select stable_query_total('insert into v1_writes values (2, null); select i::bigint as n from v1_writes') as id",
        "select count(*) as id from v1_writes",
    ], [(3, "quoted ';? --"), (5, None), (7, ";?"), (7, ";?"), (11, "from appender"), (2,), (19,), (35,), (6,)])
    run("select stable_query_total('select stable_query_total(null::varchar) as n')",
        error="there is no function stable_query_total")
    print("ok DuckDB C v1 nested SQL", flush=True)


def checks(binary, bridge, include, folder, platform):
    from check_v1 import package

    path = folder / "duck_query_v1.duckdb_extension"
    build("duck_query_v1.c", include, path)
    package(path, platform, "v1.5.6")
    queries(binary, bridge, path)
