"""Exercise a host-aware native library against live Iceblood statements."""

import json
import os
from pathlib import Path
import subprocess
import tempfile

from check import cli


def script(binary, plugin, statements, expected, *, workers=1, options=(), error=None):
    # Run every statement in one session. Only the probes project 'id'.
    sql = "; ".join(statements)
    # --no-init skips init.sql but still permits a catalog from the environment.
    env = os.environ.copy()
    env.pop("ICEBERG_CATALOG_URI", None)
    command = [binary, "--no-init", "--workers", str(workers), "--mode", "jsonlines",
               *options, "--extension", plugin]
    # Continue after a failed statement to inspect the same session.
    if error:
        text = ".bail off\n" + ";\n".join(statements) + ";\n"
    else:
        text = None
        command.append(sql)
    result = subprocess.run(command, input=text, env=env, text=True, capture_output=True, timeout=30)
    rows = [tuple(row.values()) for row in map(json.loads, result.stdout.splitlines()) if "id" in row]
    if result.returncode != int(bool(error)) or (error and error not in result.stderr) or rows != expected:
        raise AssertionError(f"{sql}\nexpected {expected!r}, error {error!r}\nexit {result.returncode}\n"
                             f"{result.stderr}\n{result.stdout}")
    return result


def table(sql):
    return "host_rows('" + sql.replace("'", "''") + "')"


def read(sql):
    return "select * from " + table(sql)


def released(result):
    if result.stderr.count("host_query close: 0 live") != 1:
        raise AssertionError(f"unreleased query results\n{result.stderr}")


def checks(binary, library):
    callbacks(binary, library)
    statement_frames(binary, library)
    # The initializer may bind previously registered scalars. A query from the scalar
    # itself must never wait on its own worker, even with just one dispatch thread.
    dependency = f"{library}=probe"
    init = f"{library}=select 42 + host_probe('') as id, 'OK' as label"
    cli(binary, dependency, init, workers=1, lifecycle=("host_query",))(
        "select host_probe('select 42::bigint as id, ''OK'' as label')", [(1,)])
    recursive = f"{library}=select host_probe('select 42::bigint as id, ''OK'' as label') as id, 'OK' as label"
    cli(binary, dependency, recursive, workers=1)("select 1", error="recursive extension registration query")
    guarded = script(binary, f"{library}=scopes", [
        "create temp table guarded(n bigint)", "insert into guarded values (7)",
        "create secret scoped (type demonstration)", "select 3::bigint as id",
        "select n as id from guarded",
    ], [(3,), (7,)])
    assert "post_bind read-only" in guarded.stderr, guarded.stderr
    released(guarded)
    with tempfile.TemporaryDirectory() as tmp:
        options = ("--temp", tmp)
        startup = "create temp table boot as select 42::bigint as id, 'OK' as label; "
        failed = cli(binary, f"{library}={startup}select missing_at_startup", options=options)(
            "select 1", error="there is no column missing_at_startup")
        if "host_query close:" in failed.stderr:
            raise AssertionError(f"closed a rejected extension\n{failed.stderr}")
        plugin = f"{library}={startup}create temp view ready as from boot; select * from ready"
        released(script(binary, plugin, [
            "select * from ready", read("update boot set id = id + 1 returning id, label"),
            "select * from ready",
        ], [(42, "OK"), (43, "OK"), (43, "OK")], options=options))
        writes(binary, library, options)
        if files := list(Path(tmp).iterdir()):
            raise AssertionError(f"leaked temporary storage: {files}")


def callbacks(binary, library):
    run = cli(binary, library, lifecycle=("host_query",))

    # Reuse one SQL string before, during and after an uncommitted change.
    rows = read("select id, label from items order by id nulls last")
    permissions = read("select readonly::bigint as id, is_insertable_into as label "
                       "from duckdb_databases() join information_schema.tables on database_name = table_catalog "
                       "where database_name = current_database() and table_schema = current_schema() "
                       "and table_name = 'products'")
    tables = read("select 0::bigint as id, table_catalog || '.' || table_schema || '.' || "
                  "table_name || ' ' || table_type as label from information_schema.tables")
    p = script(binary, library, [
        read("select 0::bigint as id, database_name || '/' || current_database() as label "
             "from duckdb_databases()"),
        tables,
        "create temp table items(id bigint, label varchar)",
        "insert into items values (1, 'café'), (null, ''), (2, null)",
        tables,
        read("select ordinal_position::bigint as id, column_name || ' ' || data_type as label "
             "from information_schema.columns where table_name='items' order by ordinal_position"),
        rows, "begin", "insert into items values (3, 'new')", rows, "rollback", rows,
        "drop table items", tables,
        "attach ':memory:' as inventory", "use inventory", "create schema stock",
        read("select 0::bigint as id, catalog_name || '.' || schema_name as label "
             "from information_schema.schemata where catalog_name='inventory' order by schema_name"),
        "create table products(n int)", permissions, "begin transaction read only", permissions, "rollback",
    ], [
        (0, "iceberg/iceberg"), (0, "temp.main.items LOCAL TEMPORARY"), (1, "id BIGINT"), (2, "label VARCHAR"),
        (1, "café"), (2, None), (None, ""),
        (1, "café"), (2, None), (3, "new"), (None, ""),
        (1, "café"), (2, None), (None, ""),
        (0, "inventory.main"), (0, "inventory.stock"), (0, "YES"), (1, "NO"),
    ])
    released(p)

    run(read("select 1::bigint as id, '' as label where false"), [])
    many = table("select i as id, 'a' || chr(0) || 'b' as label from range(9001) t(i)")
    run(f"select sum(id), sum(length(label)) from {many}", [(sum(range(9001)), 27003)])
    run(f"select hex(label) from {many} limit 1", [("610062",)])
    repeated = table("select i as id, repeat('x', 1024) as label from range(4096) t(i)")
    cli(binary, library, workers=1, memory=16, lifecycle=("host_query",))(
        f"select count(*) from {repeated}", error="nested SQL result exceeds the extension memory limit")
    run(read("select 1::bigint as id"), error="expected id BIGINT and label VARCHAR")
    run(read("select missing_in_callback"), error="there is no column missing_in_callback")
    run(read("select * from host_rows('select 1')"), error="there is no table function host_rows")
    run("create macro recur() as host_batch(); " + read("select recur()"),
        error="there is no function host_batch")
    run("create sequence s; " + read("select nextval('s')"), error="no sequence called s")
    for statement in ("begin", "commit", "rollback"):
        run("begin; " + read(statement), error="nested SQL cannot control the transaction")
    run("create temp table items(id bigint); begin transaction read only; " +
        read("insert into items values (1)"), error="nested SQL cannot change a read-only session or transaction")


def writes(binary, library, options):
    rows = "select id, label from items order by id"
    released(script(binary, library, [
        read("create temp table items(id bigint, label varchar); insert into items values (1, 'a;b'); " + rows),
        rows, "begin", "insert into items values (2, 'outer')",
        read("update items set label = 'inner' where id = 2 returning id, label"),
        rows, "rollback", rows,
        "begin", read("insert into items values (3, 'keep') returning id, label"), "commit", rows,
        read("delete from items where id = 1 returning id, label"), rows,
        read("attach ':memory:' as scratch; create table scratch.t as from items; select * from scratch.t"),
        "select * from scratch.t",
    ], [
        (1, "a;b"), (1, "a;b"), (2, "inner"), (1, "a;b"), (2, "inner"), (1, "a;b"),
        (3, "keep"), (1, "a;b"), (3, "keep"), (1, "a;b"), (3, "keep"), (3, "keep"), (3, "keep"),
    ], options=options))

    # Distinguish failure in nested SQL, rejection of its successful result
    # by the callback, and failure to export an otherwise valid result.
    setup = "create temp table items as select 5::bigint as id, 'before' as label"
    for last, message in [
        ("select bad_after_write", "there is no column bad_after_write"),
        ("select id from items", "expected id BIGINT and label VARCHAR"),
        ("select i as id, repeat('x', 1024) as label from range(4096) t(i)",
         "nested SQL result exceeds the extension memory limit"),
    ]:
        released(script(binary, library, [
            setup, read("delete from items; " + last), rows,
        ], [(5, "before")], error=message, options=(*options, "--memory", "16")))

    # COMMIT after callback failure must also discard earlier caller writes.
    failed = script(binary, library, [
        setup, "begin", "insert into items values (8, 'pending')",
        read("delete from items; select 1 as bad_schema"), "commit", rows,
    ], [(5, "before")], error="expected id BIGINT and label VARCHAR", options=options)
    released(failed)
    if "nothing was committed" not in failed.stderr:
        raise AssertionError(f"expected aborted transaction\n{failed.stderr}")

    # The nested write and its callback succeed. Only the outer query fails.
    changed = table("update items set id = 6 returning id, label")
    released(script(binary, library, [
        setup, f"select error('outer saw ' || id) from {changed}", rows,
    ], [(5, "before")], error="outer saw 6", options=options))

    released(script(binary, library, [
        "create temp table batches(n bigint)",
        "select sum(host_batch()) as id from range(4096)",
        "select sum(n) as id, count(*) > 1 as concurrent from batches",
    ], [(4096,), (4096, True)], workers=2, options=options))


def statement_frames(binary, library):
    with tempfile.TemporaryDirectory() as folder:
        options = ("--folder", folder)
        changed = table("update items set id = id + 1 returning id, label")
        rows = "select id, label from items order by id"
        released(script(binary, library, [
            "create temp table items(id bigint, label varchar)",
            "do $$ begin insert into items values (1, 'first'); "
            f"perform * from {changed}; insert into items values (3, 'last'); end $$",
            rows,
        ], [(2, "first"), (3, "last")], options=options))

        released(script(binary, library, [
            "create temp table items as select 1::bigint as id, 'before' as label",
            "with gone as (delete from items returning id) select * from " + changed,
            rows,
        ], [(1, "before")], options=options, error="nested SQL writes require an executing query"))

        for source in ["values (nextval('ids'), 'direct')", "(label) values ('default')"]:
            released(script(binary, library, [
                "create or replace sequence ids",
                "create temp table items(id bigint default nextval('ids'), label varchar)",
                read("insert into items " + source + " returning id, label"),
                rows, "select nextval('ids') as id",
            ], [(1,)], options=options, error="no sequence called"))
