"""Check that Delta writes require a successful, direct execution."""

import argparse
from pathlib import Path
import tempfile

from cpp_commit import command, quote, run, setup, unchanged


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    cmd = command(args.iceblood, args.bridge, args.package)
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder, "stock")
        sql = setup(root, args.iceblood)
        original = unchanged(root)
        export = "from delta_export()"
        registry = (
            "create table ducklake_inlined_data_tables(table_id bigint,table_name varchar,schema_version bigint); "
            "insert into ducklake_inlined_data_tables values(2,'ducklake_inlined_data_2_1',1); "
        )
        for statement, error in [
            (registry + "update ducklake_inlined_data_tables set schema_version=null; " + export, "inlined table identity"),
            (registry + "update ducklake_inlined_data_tables set schema_version=2; " + export, "inlined data table name"),
            (registry + "insert into ducklake_inlined_data_tables select * from ducklake_inlined_data_tables; "
             + export, "duplicate DuckLake inlined data table"),
            (registry + "create table ducklake_inlined_data_2_1 as select null::bigint as _ducklake_end_snapshot; "
             + export, "invalid DuckLake inlined system columns"),
            (registry + "create table ducklake_inlined_data_2_1 as select null::bigint as end_snapshot; "
             "delete from ducklake_data_file; " + export, "invalid DuckLake inlined system columns"),
            ("explain select * " + export, "standalone"),
            ("select missing_column " + export, "missing_column"),
            ("select * " + export + " where false", "standalone"),
            ("select * from (select * " + export + ") t", "standalone"),
            ("update ducklake_table set table_uuid=null; " + export, "table UUID"),
            ("begin; call delta_export()", "transaction"),
            ("begin transaction read only; " + export, "reading only"),
            ("set enable_external_access=false; " + export, "external access is disabled"),
        ]:
            run(cmd, sql + statement, error)
            assert unchanged(root) == original, statement

        # A foreign log on the second target must be detected before the
        # first table is published. Selection can exclude that target.
        other = Path(folder, "warehouse")
        setup(other, args.iceblood)
        log = other / "_delta_log"
        log.mkdir()
        (log / f"{0:020}.json").write_text('{}\n')
        before = unchanged(log)
        sql += (
            f"insert into ducklake_table values (1,3,'warehouse','warehouse',{quote(other)},false,null); "
            "insert into ducklake_column select column_order,nulls_allowed,3,column_id,column_name,"
            "column_type,parent_column,begin_snapshot,end_snapshot from ducklake_column where table_id=2; "
            "insert into ducklake_data_file select 3,2,begin_snapshot,end_snapshot,path,path_is_relative,"
            "record_count,file_size_bytes from ducklake_data_file where table_id=2; "
        )
        run(cmd, sql + export, "existing Delta log")
        assert unchanged(log) == before and unchanged(root) == original
        # A diagnostic write failure must not make a completed publication
        # look like a failed query. A directory cannot be a profile file.
        sql += f"set profiling_output={quote(other)}; set enable_profiling='json'; "
        assert run(cmd, sql + "call delta_export(tables := ['stock'])") == [
            ["inventory.stock", "needs_export", 1, "Data snapshot 1 exported to Delta", "Ready for export"]
        ]
        assert (root / "_delta_log" / "_last_checkpoint").is_file() and unchanged(log) == before
    print("Delta execution, binding, transaction, file access and preflight checks passed")


if __name__ == "__main__":
    main()
