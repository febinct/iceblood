"""Run signed table_inspector over persistent Iceberg snapshots."""

import argparse
import json
from pathlib import Path
import tempfile

from check import cli
from host_query import script


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    required = "inspect_database() requires a persistent database"
    script(binary, plugin, ["select * from inspect_database()"], [], error=required)
    with tempfile.TemporaryDirectory() as folder:
        options = ("--folder", folder)
        run = cli(binary, plugin, options=options)
        run("call inspect_database()", [])
        run("select count(*) from inspect_database()", [(0,)])
        run("select * from inspect_database('missing')", error="Catalog 'missing' does not exist")
        run("select * from inspect_database(null)", error="non-null text database name")
        run("select * from inspect_database('x', 'y')", error="no overload of inspect_database")
        count = "select count(*) as id from inspect_database()"
        script(binary, plugin, [
            "create table docs(body varchar)",
            "insert into docs values ('a green apple'), ('a red apple')",
            "insert into docs values ('an orange')",
            "create index words on docs using text (body)",
            "create schema sales",
            "create table sales.orders(n bigint)",
            "create view report as select * from docs",
            "create temp table scratch(n bigint)",
            "select database_name as id, schema_name, table_name, persisted_data_bytes > 0 as stored, "
            "index_bytes > 0 as indexed from inspect_database() order by schema_name, table_name",
            "select i.persisted_data_bytes = (select sum(file_size_in_bytes) from docs.data_files) as id "
            "from inspect_database('IcE' || 'bErG') i where i.table_name = 'docs'",
            "begin", "create table extra(n bigint)", count, "rollback", count,
            "attach ':memory:' as scratchdb", "use scratchdb", "create table local_data(n bigint)",
            "select count(*) as id from inspect_database('iceberg')",
            "select * from inspect_database()",
        ], [("iceberg", "main", "docs", True, True), ("iceberg", "sales", "orders", False, False),
            (True,), (3,), (2,), (2,)], options=options, error=required)
        # Reopen the folder and independently check the persisted index size.
        run("select index_bytes from inspect_database() where table_name = 'docs'",
            [(index_bytes(binary, plugin, options),)])
        script(binary, plugin, [
            f"create table outside (n bigint) with (format = 'csv', location = '{folder}/csv')",
            "select * from inspect_database()",
        ], [], options=options, error="inspect_database cannot measure external tables")
    print("ok table_inspector persistence, table and index sizes, schemas, rollback and validation")


def index_bytes(binary, plugin, options):
    result = script(binary, plugin, ["show indexes from docs"], [], options=options)
    rows = [json.loads(line) for line in result.stdout.splitlines()]
    assert len(rows) == 1 and rows[0]["bytes"] > 0, rows
    return rows[0]["bytes"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    checks(args.iceblood, args.bridge.resolve(), args.package.resolve())
