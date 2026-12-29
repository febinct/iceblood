"""Export real DuckLake metadata and compare each result with an independent Delta reader.

Run with a test interpreter that has DuckDB plus matching ducklake and delta packages.
Iceblood receives only the metadata tables, source files and the signed exporter.
"""

import argparse
from pathlib import Path
import tempfile

from cpp_commit import command, quote, run


TABLES = """
    ducklake_metadata ducklake_schema ducklake_table ducklake_column ducklake_snapshot
    ducklake_snapshot_changes ducklake_data_file ducklake_file_column_stats ducklake_delete_file
    ducklake_schema_versions ducklake_inlined_data_tables ducklake_column_mapping ducklake_name_mapping
""".split()


def compare(db, cmd, root, version, table="t"):
    sql = "attach ':memory:' as __ducklake_metadata_lake; use __ducklake_metadata_lake; "
    for name in TABLES:
        path = quote(root / f"{name}-{version}.parquet")
        db.execute(f"copy (from __ducklake_metadata_lake.{name}) to {path} (format parquet)")
        sql += f"create table {name} as from read_parquet({path}); "
    expected = db.execute(f"from lake.{table} order by 1").fetchall()
    result = run(cmd, sql + f"select status from delta_export(tables := ['{table}'])")
    assert result == [["needs_export"]], (version, result)
    path = str(root / "data/main" / table)
    got = db.execute("select * from delta_scan(?) order by 1", [path]).fetchall()
    assert got == expected, (version, expected, got)


def check(db, cmd, root):
    db.execute(f"attach {quote('ducklake:' + str(root / 'src.db'))} as lake "
               f"(data_path {quote(root / 'data')}, data_inlining_row_limit 0)")
    db.execute("create table lake.t(id integer, val varchar); "
               "insert into lake.t values(1,'one'),(2,'two'); delete from lake.t where id=1")
    compare(db, cmd, root, 0)
    db.execute('alter table lake.t rename val to "full name"')
    db.execute("alter table lake.t add column val varchar default 'fresh'; "
               "alter table lake.t alter id set data type bigint; insert into lake.t values(4,'four',null)")
    compare(db, cmd, root, 1)
    source = quote(root / "external.parquet")
    db.execute(f"""copy (select 9::bigint as ID, 'nine' as "full name", 'imported' as val)
                   to {source} (format parquet)""")
    db.execute(f"call ducklake_add_data_files('lake','t',{source})")
    compare(db, cmd, root, 2)
    db.execute("alter table lake.t drop column val; alter table lake.t add column val int default 42")
    compare(db, cmd, root, 3)
    # The transaction leaves only the final spelling in ducklake_column,
    # but the Parquet footer retains the original spelling and field id.
    db.execute("begin; alter table lake.t add column original integer; "
               "insert into lake.t values(11,'eleven',7,9); "
               "alter table lake.t rename column original to final; commit")
    compare(db, cmd, root, 4)


def legacy_imports(db, cmd, root, directory):
    # DuckLake collapses bare repeated groups and uses positional map keys.
    # Exercise the upstream fixtures without bundling them in Iceblood.
    for name in ("list_bag", "list_two_level_element", "map_swapped_children", "nested_repeated_groups"):
        path = quote((directory / f"{name}.parquet").resolve(strict=True))
        db.execute(f"create table lake.{name} as from read_parquet({path}) limit 0")
        db.execute(f"call ducklake_add_data_files('lake','{name}',{path})")
        compare(db, cmd, root, name, name)


def main():
    import duckdb

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    parser.add_argument("--extension-directory")
    parser.add_argument("--ducklake-fixtures", type=Path, help="DuckLake's data/parquet directory")
    args = parser.parse_args()
    config = dict(threads=1, autoload_known_extensions=False, autoinstall_known_extensions=False)
    if args.extension_directory:
        config["extension_directory"] = args.extension_directory
    with tempfile.TemporaryDirectory() as folder, duckdb.connect(config=config) as db:
        db.execute("load ducklake")
        db.execute("load delta")
        cmd = command(args.iceblood, args.bridge, args.package)
        check(db, cmd, Path(folder))
        if args.ducklake_fixtures:
            legacy_imports(db, cmd, Path(folder), args.ducklake_fixtures)
    print("DuckLake and Delta agree across five snapshots with deletes, imports and schema changes")


if __name__ == "__main__":
    main()
