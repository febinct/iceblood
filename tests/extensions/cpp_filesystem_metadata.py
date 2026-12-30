"""Exercise the filesystem_metadata binder and its duck_schema history."""

import argparse
from pathlib import Path
import tempfile

from check import cli
from host_query import script


def checks(binary, bridge, duck_schema, package):
    plugin = f"{bridge}={duck_schema};{package}"
    version = "select current_version as id, target_version, up_to_date from fs_metadata_schema_version()"
    cli(binary, f"{bridge}={package}")(version, error="Extension 'duck_schema' is required")
    run = cli(binary, plugin)
    run("select * from fs_metadata_schema_version(catalog_name := 'missing')",
        error="Catalog 'missing' does not exist")
    run("select * from fs_metadata_schema_version('x')", error="named argument catalog_name")
    run("call fs_metadata_schema_version()", [("iceberg", "_fs_metadata", "dir_metadata", 1, 1, True)])
    result = script(binary, plugin, [
        "select count(*) as id from fs_metadata_schema_version()",
        "select catalog_name as id, schema_name, table_name, current_version, target_version, up_to_date "
        "from fs_metadata_schema_version(catalog_name := null)",
        "select count(*) as id from _fs_metadata.dir_metadata",
        "select current_version as id, description, table_definition is not null as has_ddl "
        "from duck_schema_version('dir_metadata', schema_name := '_fs_metadata')",
        "begin",
        "update _duck_schema.table_versions set status = 'ROLLED_BACK' where target_schema = '_fs_metadata'",
        version,
        "rollback",
        version,
        "attach ':memory:' as \"Aux\"",
        "use Aux",
        version,
        "create schema Aux._duck_schema",
        "create table Aux._duck_schema.table_versions as "
        "select target_schema, target_table, version, status, null::varchar as table_definition, "
        "null::varchar as description, null::timestamp as applied_at from (values "
        "('_fs_metadata','dir_metadata',2,'APPLIED'),('_fs_metadata','dir_metadata',4,'ROLLED_BACK'),"
        "('other','dir_metadata',8,'APPLIED'),('_fs_metadata','other',5,'APPLIED')) "
        "as h(target_schema,target_table,version,status)",
        "select a.catalog_name as id, a.current_version, a.up_to_date, b.catalog_name, b.current_version as original "
        "from fs_metadata_schema_version(catalog_name := 'a' || 'UX') a "
        "cross join fs_metadata_schema_version(catalog_name := 'Iceberg') b",
        "select current_version as id from fs_metadata_schema_version(catalog_name := '   ')",
    ], [
        (1,), ("iceberg", "_fs_metadata", "dir_metadata", 1, 1, True), (0,),
        (1, "create _fs_metadata.dir_metadata table", True),
        (0, 1, False), (1, 1, True), (0, 1, False), ("Aux", 2, False, "iceberg", 1), (2,),
    ])
    assert "private DuckDB query execution is unsupported" not in result.stderr, result.stderr
    # Folder catalogs cannot roll back creation of two schemas and tables.
    with tempfile.TemporaryDirectory() as folder:
        script(binary, plugin, [version], [(0, 1, False)], options=("--folder", folder))
        assert not (Path(folder) / "_fs_metadata").exists()
        assert not (Path(folder) / "_duck_schema").exists()
    print("ok filesystem_metadata startup, version history, rollback and catalog selection")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("duck_schema", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    checks(args.iceblood, args.bridge.resolve(), args.duck_schema.resolve(), args.package.resolve())
