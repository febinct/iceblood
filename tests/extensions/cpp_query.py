"""Exercise the C++ worker's connection against Iceblood for each package version."""

from check import cli
from host_query import script


def checks(binary, bridge, library):
    plugin = f"{bridge}={library}"
    run = cli(binary, plugin)

    def query(sql, *, catch=False):
        expr = "cpp_query('" + sql.replace("'", "''") + "')"
        return f"select try({expr}) as id" if catch else f"select {expr} as id"

    # A macro installed through the catalog lives in the enclosing session.
    # The package owns its rendering, which must contain only one definition.
    script(binary, plugin, [
        "select cpp_macro('() AS (42)') as id", "select loaded_macro() as id",
        "select cpp_macro_if_absent('() AS (99)') as id", "select loaded_macro() as id",
        "begin", "select cpp_macro('() AS (7)') as id", "select loaded_macro() as id",
        "rollback", "select loaded_macro() as id",
    ], [(1,), (42,), (1,), (42,), (1,), (7,), (42,)])
    # A qualified attached macro and a session macro must stay distinct.
    script(binary, plugin, [
        "create macro loaded_macro() as 3", "attach ':memory:' as aux",
        "create macro aux.main.loaded_macro() as 4", "use aux",
        "select cpp_macro('() AS (5)') as id",
        "select iceberg.main.loaded_macro() as id, aux.main.loaded_macro() as other",
    ], [(3, 4)], error="catalog is read-only")
    script(binary, plugin, [
        "create macro loaded_macro() as 3",
        "select cpp_macro('() AS (5); create macro extra() AS (8)') as id",
        "select loaded_macro() as id",
    ], [(3,)], error="expected exactly one CREATE MACRO")
    script(binary, plugin, [
        "create macro loaded_macro() as 3", "begin transaction read only",
        "select cpp_macro('() AS (5)') as id", "rollback", "select loaded_macro() as id",
    ], [(3,)], error="catalog is read-only")

    # The rewritten tree must render to just one statement of its declared
    # kind. Neither a batch nor a mislabeled write can mutate the session.
    script(binary, plugin, [
        "create temp table parsed_items as select 37::bigint as id",
        "select cpp_parsed('select id from parsed_items') as id",
        "select cpp_parsed('delete from parsed_items returning id') as id",
        "select id from parsed_items",
    ], [(37,), (37,)], error="rendered SQL statement type mismatch")
    run("select cpp_parsed('select 1; select 2')", error="expected exactly one SQL statement")
    run("select cpp_parsed('select nonexistent_id')", error="there is no column nonexistent_id")

    # Extract two independent trees, copy them, then bind in another client.
    # The second statement consumes the first result after both binds.
    script(binary, plugin, [
        "create temp table bound_items as select 37::bigint as id",
        "select cpp_bind_signature('select id from bound_items where '';'' = '';''; "
        "select $1::bigint + $1::bigint as id /* ; ? */') as id",
        "select cpp_bind_insert('insert into bound_items values (99) returning id') as id",
        "select id from bound_items",
    ], [(74,), (1,), (37,)])
    run("select cpp_bind_signature('select * from (select 1_000::bigint) x(id); select ?::bigint as id')", [(1000,)])
    run("select cpp_bind_insert('insert into bound_items values ($2) returning id')",
        error="binding requires consecutive positional parameters")
    run("select cpp_bind_signature('select 10::bigint as id; select ?::bigint + missing as id')",
        error="there is no column missing")
    run("select cpp_bind_signature('select 1; create temp table unbound(n int)')",
        error="extraction requires SELECT statements")
    run("select cpp_bind_signature('select 1; select $2::bigint as id')",
        error="extraction requires consecutive positional parameters")
    run("select cpp_bind_insert('select 42 as id')", error="rendered SQL statement type mismatch")

    # The fixture prepares once and executes twice. Binding (including NULL
    # and embedded NUL bytes) must work for reads and for writes, and neither
    # describe nor the rejected calls may execute the insert.
    run("select cpp_prepared('select ?::bigint as id, ?::varchar as label /* ?; */')", [(68,)])
    run("select cpp_prepared('select 1; select 2')", error="expected exactly one SQL statement")
    script(binary, plugin, [
        "create temp table prepared_items(id bigint, label varchar)",
        "select cpp_prepared('insert into prepared_items values (?, ?) returning id, label') as id",
        "select id, hex(label) from prepared_items order by id",
    ], [(68,), (-31, "71756F74656420273F3B007461696C"), (99, None)])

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
    # Random access is independent of Fetch and outlives the detached result.
    run("select cpp_collect('select i, i::varchar from range(0) t(i)')", [(0,)])
    run("select cpp_collect('select nullif(i, 2047), coalesce(nullif(i, 2047)::varchar, ''NULL'') "
        "from range(4101) t(i) order by i')", [(sum(range(4101)) - 2047,)])
    run("select cpp_collect('select -1000000000000123::bigint, ''-1000000000000123''')", [(-1000000000000123,)])
    run("select cpp_collect('select missing_in_worker')", error="there is no column missing_in_worker")
    script(binary, plugin, [
        query("create temp table items(id bigint, label varchar); insert into items values (8, 'x'); "
              "select id, label from items"),
        rows, "begin", query("update items set id = id + 9 returning id, label"),
        "select id from items", "rollback", rows,
        query("insert into items values (5, 'x') returning id, label"), rows,
    ], [(8,), (8,), (17,), (17,), (8,), (5,), (13,)])
    script(binary, plugin, [
        "create temp table items as select 7::bigint as id, 'x' as label",
        query("select id, label from items order by id"), "select count(added) as id from items",
    ], [(7,), (0,)])
    # A failed scalar can turn into NULL under TRY, but its writes must never commit.
    for catch, message in [(False, "bad nested SQL result schema"),
                           (True, "failed to return a nested SQL result")]:
        script(binary, plugin, [
            "create temp table items as select 7::bigint as id, 'x' as label",
            query("delete from items; select 1 as bad_schema", catch=catch), rows,
        ], [(7,)], error=message)
    run(query("select cpp_query('select 1')"), error="there is no function cpp_query")
