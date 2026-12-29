"""Check DuckLake metadata translation and refuse misleading Delta logs."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from cpp_commit import actions, command, quote, run, setup


def first_commit(root):
    return {k: v for action in actions(root / "_delta_log", 0) for k, v in action.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    cmd = command(args.iceblood, args.bridge, args.package)
    export = "from delta_export()"
    # A new nullable subtree needn't be present in the old file.
    advance = (
        "insert into ducklake_snapshot values (2); "
        "insert into ducklake_snapshot_changes values (2, 'altered_table:2'); "
    )
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        sql = setup(root, args.iceblood) + advance
        (root / "part.parquet").rename(root / "part #1%.parquet")
        sql += (
            "update ducklake_data_file set path='part #1%.parquet', path_is_relative=true; "
            "insert into ducklake_column values "
            "(4,true,2,3,'extra','struct',null,2,null),"
            "(1,true,2,4,'items','list',3,2,null),"
            "(0,false,2,5,'element','decimal(18, 2)',4,2,null),"
            "(2,true,2,6,'attrs','map',3,2,null),"
            "(1,true,2,7,'value','boolean',6,2,null),"
            "(2,false,2,8,'key','varchar',6,2,null); "
            "delete from ducklake_file_column_stats; "
            "insert into ducklake_file_column_stats values "
            "(1,1,2,'1','2',0),(1,2,2,'a','b',0),(1,7,2,'false','true',0); "
        )
        rows = run(cmd, sql + export)
        assert rows[0][2] == 2, rows
        commit = first_commit(root)
        add = commit["add"]
        assert add["path"] == "part%20%231%25.parquet", add
        assert json.loads(add["stats"]) == {
            "numRecords": 2,
            "minValues": {"id": "1", "label": "a"},
            "maxValues": {"id": "2", "label": "b"},
            "nullCount": {"id": 0, "label": 0},
        }, add
        fields = json.loads(commit["metaData"]["schemaString"])["fields"]
        assert [f["name"] for f in fields] == ["id", "label", "extra"], fields
        items, attrs = fields[2]["type"]["fields"]
        assert items["type"] == {"type": "array", "elementType": "decimal(18,2)", "containsNull": False}
        assert attrs["type"] == {"type": "map", "keyType": "string", "valueType": "boolean", "valueContainsNull": True}

    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        file = quote(root / "part.parquet")
        source = "select i::integer as id, 'a'::varchar as label from range(2) t(i)"
        subprocess.run([args.iceblood, "--no-init", "--workers", "1",
                        f"copy ({source}) to {file} (format parquet)"], check=True, stdout=subprocess.DEVNULL, timeout=30)
        base = setup(root, args.iceblood)
        run(cmd, base + export, "Parquet type mismatch")
        assert not (root / "_delta_log").exists()
        sql = base + advance
        sql += (
            "update ducklake_column set begin_snapshot=2 where column_id=1; "
            "insert into ducklake_column values (0,true,2,1,'id','int32',null,1,2); "
        )
        run(cmd, sql + export)
        commit = first_commit(root)
        assert commit["protocol"]["readerFeatures"] == ["typeWidening"]
        field = json.loads(commit["metaData"]["schemaString"])["fields"][0]
        assert field["metadata"]["delta.typeChanges"] == [{"fromType": "integer", "toType": "long"}], field

    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        file = quote(root / "part.parquet")
        source = ("select i::bigint as id, 'a' as label, "
                  "{'items':[i::bigint], 'attrs':map(['name'], [true])} as extra from range(2) t(i)")
        subprocess.run([args.iceblood, "--no-init", "--workers", "1",
                        f"copy ({source}) to {file} (format parquet)"], check=True, stdout=subprocess.DEVNULL, timeout=30)
        base = setup(root, args.iceblood) + (
            "insert into ducklake_column values "
            "(3,true,2,3,'extra','struct',null,1,null),"
            "(1,true,2,4,'items','list',3,1,null),"
            "(0,true,2,5,'element','int64',4,1,null),"
            "(2,true,2,6,'attrs','map',3,1,null),"
            "(1,true,2,7,'value','boolean',6,1,null),"
            "(2,false,2,8,'key','varchar',6,1,null); "
        )
        for column in (5, 7):
            change = f"update ducklake_column set column_type='double' where column_id={column}; "
            run(cmd, base + change + export, "Parquet type mismatch")
            assert not (root / "_delta_log").exists()
        run(cmd, base + export)
        assert first_commit(root)["add"]["path"] == "part.parquet"

    # An initial default applies only to absent fields. A dropped id
    # must never leak through to a new column with the same spelling.
    reader = [args.iceblood, "--no-init", "--workers", "1", "--mode", "json"]
    previous = "insert into ducklake_column values (0,true,2,1,'id','int64',null,1,2); "
    for change, name, expected in [
        ("alter table ducklake_column add column initial_default varchar; "
         "insert into ducklake_column values (3,true,2,3,'added','int64',null,2,null,'7'); ", "added", [7, 7]),
        *[(f"update ducklake_column set column_name='{name}', begin_snapshot=2 where column_id=1; " + previous,
           name, [1, 2]) for name in ("bad name", "newid")],
        *[(f"update ducklake_column set column_name='{name}', column_id=3, begin_snapshot=2 where column_id=1; "
           + previous, name, [None, None]) for name in ("ID", "id")],
    ]:
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            sql = setup(root, args.iceblood) + advance + change
            assert run(cmd, sql + export)[0][1] == "needs_export"
            commit = first_commit(root)
            fields = json.loads(commit["metaData"]["schemaString"])["fields"]
            field = next(f for f in fields if f["name"] == name)
            column = field["metadata"].get("delta.columnMapping.physicalName", name)
            part = quote(root / commit["add"]["path"])
            result = run(reader, f'select "{column}" from read_parquet({part}) order by 1')
            assert result == [[v] for v in expected], (name, result)
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        base = setup(root, args.iceblood)
        for change, text in [
            ("alter table ducklake_data_file add column mapping_id bigint; "
             "update ducklake_data_file set mapping_id=5; ", "ducklake_column_mapping"),
            ("update ducklake_column set column_type='int64' where column_id=2; ", "Parquet type mismatch"),
            ("insert into ducklake_column values (3,false,2,3,'absent','int32',null,1,null); ", "missing required"),
            ("update ducklake_data_file set record_count=4; ", "record count mismatch"),
            ("update ducklake_data_file set file_size_bytes=12; ", "size mismatch"),
            ("update ducklake_data_file set path='../escape.parquet', path_is_relative=true; ", "invalid relative"),
            ("update ducklake_column set parent_column=99 where column_id=1; ", "unknown ducklake parent"),
            ("update ducklake_column set parent_column=1 where column_id=1; ", "cyclic"),
        ]:
            run(cmd, base + change + export, text)
            assert not (root / "_delta_log").exists()
        with (root / "part.parquet").open("r+b") as part:
            part.write(b"BAD!")
        run(cmd, base + export, "invalid Parquet header")
        assert not (root / "_delta_log").exists()
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        base = setup(root, args.iceblood)
        run(cmd, base + export)
        renamed = base + advance + (
            "update ducklake_table set end_snapshot=2; "
            "insert into ducklake_table select schema_id,table_id,'fresh',table_uuid,path,path_is_relative,null "
            "from ducklake_table where table_id=2; "
        )
        assert run(cmd, renamed + export)[0][0] == "inventory.fresh"
        assert actions(root / "_delta_log", 1)[1]["metaData"]["name"] == "fresh"
        assert run(cmd, renamed + "from delta_export(tables := ['fresh'])")[0][0] == "inventory.fresh"
        assert len(list((root / "_delta_log").glob("*.json"))) == 2
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        base = setup(root, args.iceblood)
        diff = ("insert into ducklake_schema values (1,'old','schema','/unused',false,1); "
                "update ducklake_column set column_type='json' where column_id=2; "
                "insert into ducklake_file_column_stats values (1,1,0,null,null,0), (1,2,2,'a','z',0); ")
        assert run(cmd, base + diff + export)[0][0] == "inventory.stock"
        stats = json.loads(first_commit(root)["add"]["stats"])
        assert stats["minValues"] == stats["maxValues"] == stats["nullCount"] == {}
    print("Delta nested schema, widening, file paths, bounds and invalid metadata matched")


if __name__ == "__main__":
    main()
