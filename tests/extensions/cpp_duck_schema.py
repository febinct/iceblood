"""Run the signed duck_schema_version overloads over Iceblood history tables."""

import argparse
from pathlib import Path

from check import cli
from host_query import script


SETUP = [
    "attach ':memory:' as \"Mgmt\"",
    "create schema Mgmt._duck_schema",
    "create table Mgmt._duck_schema.table_versions ("
    "target_schema varchar, target_table varchar, version bigint, status varchar, "
    "table_definition varchar, description varchar, applied_at timestamp)",
    "insert into Mgmt._duck_schema.table_versions values "
    "('main','sales',4,'ROLLED_BACK','four','future',timestamp '2024-05-30 15:16:17'),"
    "('main','sales',1,'APPLIED','one','first',timestamp '2022-01-01 00:00:00'),"
    "('main','sales',2,'APPLIED','two',null,timestamp '2024-02-29 07:08:09.123456'),"
    "('other','sales',3,'APPLIED',null,'theirs',timestamp '2023-12-01 00:00:00'),"
    "('other','o''neil',5,'ROLLED_BACK','draft','gone',timestamp '2022-01-01 00:00:00')",
]


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    run = cli(binary, plugin)
    run("select count(*) from duckdb_functions() where function_name='duck_schema_version' "
        "and function_type='table' and extension_name='duck_schema'", [(2,)])
    run("call duck_schema_version()", [])
    run("select target_table = current_date::varchar from duck_schema_version(current_date::varchar)", [(True,)])
    for args, error in [
        ("null", "table_name cannot be NULL"),
        ("'x', schema_name := null", "schema_name cannot be NULL"),
        ("'   '", "table_name cannot be empty"),
        ("schema_name := ' '", "schema_name cannot be empty"),
        ("catalog_name := ''", "catalog_name cannot be empty"),
        ("catalog_name := 'absent'", "Catalog 'absent' does not exist"),
    ]:
        run(f"select * from duck_schema_version({args})", error=error)
    script(binary, plugin, [
        *SETUP,
        "select target_catalog as id, target_schema, target_table, current_version, latest_stored_version, "
        "table_definition, description, applied_at::varchar as applied "
        "from duck_schema_version('Sa' || 'LeS', catalog_name := 'mGmT')",
        "use Mgmt",
        "select target_schema as id, target_table, current_version, latest_stored_version, "
        "table_definition, description, applied_at is null as missing from duck_schema_version() order by target_schema, target_table",
        "select target_table as id from duck_schema_version(schema_name := 'OtHeR') order by target_table",
        "select target_table as id, current_version, latest_stored_version, description, applied_at "
        "from duck_schema_version('other.sales')",
        "select target_table as id, current_version, latest_stored_version "
        "from duck_schema_version('o''neil', schema_name := 'other')",
        "select a.current_version as id, b.current_version as other_version "
        "from duck_schema_version('sales') a join duck_schema_version('sales', schema_name := 'other') b "
        "on a.target_table = b.target_table",
        "create view snapshot_versions as select * from duck_schema_version(schema_name := 'main')",
        "select current_version as id, latest_stored_version from snapshot_versions",
    ], [
        ("Mgmt", "main", "sales", 2, 4, "two", None, "2024-02-29 07:08:09.123456"),
        ("main", "sales", 2, 4, "two", None, False),
        ("other", "o'neil", 0, 5, None, None, True),
        ("other", "sales", 3, 3, None, "theirs", False),
        ("o'neil",), ("sales",), ("other.sales", 0, 0, None, None), ("o'neil", 0, 5),
        (2, 3), (2, 4),
    ])
    # Iceblood pins the caller's transaction. The package's private second
    # connection in DuckDB can only see committed rows.
    version = "select current_version as id, description from duck_schema_version('sales')"
    script(binary, plugin, [
        *SETUP, "use Mgmt", "begin",
        "update Mgmt._duck_schema.table_versions set status = 'APPLIED' where version = 4",
        version, "rollback", version,
    ], [(4, "future"), (2, None)])
    print("ok duck_schema history, filters, joins, views, rollback and validation")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    checks(args.iceblood, args.bridge.resolve(), args.package.resolve())
