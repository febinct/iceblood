"""Exercise a host-aware native library against live Iceblood statements."""

import json
import os
import subprocess

from check import cli


def script(binary, plugin, statements, expected):
    # Run every statement in one session. Only the probes project 'id'.
    sql = "; ".join(statements)
    # --no-init skips init.sql but still permits a catalog from the environment.
    env = os.environ.copy()
    env.pop("ICEBERG_CATALOG_URI", None)
    result = subprocess.run([binary, "--no-init", "--workers", "1", "--mode", "jsonlines",
                             "--extension", plugin, sql], env=env, text=True, capture_output=True, timeout=30)
    rows = [tuple(row.values()) for row in map(json.loads, result.stdout.splitlines()) if "id" in row]
    if result.returncode or rows != expected:
        raise AssertionError(f"{sql}\nexpected {expected!r}\nexit {result.returncode}\n"
                             f"{result.stderr}\n{result.stdout}")
    return result


def table(sql):
    return "host_rows('" + sql.replace("'", "''") + "')"


def checks(binary, library):
    failed = cli(binary, f"{library}=select missing_at_startup")(
        "select 1", error="there is no column missing_at_startup")
    if "host_query close:" in failed.stderr:
        raise AssertionError(f"closed a rejected extension\n{failed.stderr}")

    callbacks(binary, library)


def callbacks(binary, library):
    run = cli(binary, library, lifecycle=("host_query",))

    def read(sql):
        return "select * from " + table(sql)

    # Reuse one SQL string before, during and after an uncommitted change.
    rows = read("select id, label from items order by id nulls last")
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
    ], [
        (0, "iceberg/iceberg"), (0, "temp.main.items LOCAL TEMPORARY"), (1, "id BIGINT"), (2, "label VARCHAR"),
        (1, "café"), (2, None), (None, ""),
        (1, "café"), (2, None), (3, "new"), (None, ""),
        (1, "café"), (2, None), (None, ""),
        (0, "inventory.main"), (0, "inventory.stock"),
    ])
    if p.stderr.count("host_query close: 0 live") != 1:
        raise AssertionError(f"unreleased query results\n{p.stderr}")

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
    run("create temp table items(id bigint); " + read("insert into items values (1)"), error="read-only")
    run(read("select 1; create temp table items(id bigint)"), error="end of the statement")
    run("create sequence s; " + read("select nextval('s')"), error="no sequence called s")
