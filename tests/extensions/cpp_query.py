"""Exercise the C++ worker's connection against Iceblood for each package version."""

from check import cli
from host_query import script


def checks(binary, bridge, library):
    plugin = f"{bridge}={library}"
    run = cli(binary, plugin)

    def query(sql, *, catch=False):
        expr = "cpp_query('" + sql.replace("'", "''") + "')"
        return f"select try({expr}) as id" if catch else f"select {expr} as id"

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
    script(binary, plugin, [
        query("create temp table items(id bigint, label varchar); insert into items values (8, 'x'); "
              "select id, label from items"),
        rows, "begin", query("update items set id = id + 9 returning id, label"),
        "select id from items", "rollback", rows,
        query("insert into items values (5, 'x') returning id, label"), rows,
    ], [(8,), (8,), (17,), (17,), (8,), (5,), (13,)])
    # A failed scalar can turn into NULL under TRY, but its writes must never commit.
    for catch, message in [(False, "bad nested SQL result schema"),
                           (True, "failed to return a nested SQL result")]:
        script(binary, plugin, [
            "create temp table items as select 7::bigint as id, 'x' as label",
            query("delete from items; select 1 as bad_schema", catch=catch), rows,
        ], [(7,)], error=message)
    run(query("select cpp_query('select 1')"), error="there is no function cpp_query")
