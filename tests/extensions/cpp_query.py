"""Exercise the C++ worker's connection against Iceblood for each package version."""

from check import cli
from host_query import script


def checks(binary, bridge, library):
    plugin = f"{bridge}={library}"
    run = cli(binary, plugin)

    def query(sql):
        return "select cpp_query('" + sql.replace("'", "''") + "') as id"

    # The fixture checks the schema, row count, NULL pairs and every string on fetch.
    rows = query("select id, label from items")
    script(binary, plugin, [
        "create temp table items(id bigint, label varchar)", rows,
        "insert into items values (-5, 'x'), (null, null), (7, 'x')", rows,
        "insert into items values (32, 'x')", rows,
    ], [(0,), (2,), (34,)])
    run(query("select nullif(i, 2048) as id, case when i <> 2048 then 'x' end as label "
              "from range(4101) t(i) order by i"), [(sum(range(4101)) - 2048,)])
    run(query("select missing_in_worker"), error="there is no column missing_in_worker")
    run(query("create temp table blocked(x int)"), error="read-only")
    run(query("select cpp_query('select 1')"), error="there is no function cpp_query")
