"""Exercise DuckLake column identities and nested widening across Delta snapshots."""

import argparse
import json
from pathlib import Path
import tempfile

from cpp_commit import actions, command, quote, run, setup, unchanged


EXPORT = "select status from delta_export()"
FIELD_ID = "delta.columnMapping.id"
PHYSICAL = "delta.columnMapping.physicalName"
MAX_ID = "delta.columnMapping.maxColumnId"
CHANGES = "delta.typeChanges"


def snapshot(number):
    return (f"insert into ducklake_snapshot values ({number}); "
            f"insert into ducklake_snapshot_changes values ({number},'altered_table:2'); ")


def mapped(log, version, maximum, widening=False):
    commit = actions(log, version)
    features = {"columnMapping"}
    if widening:
        features.add("typeWidening")
    assert set(commit[2]["protocol"]["readerFeatures"]) == features, commit
    metadata = commit[1]["metaData"]
    assert metadata["configuration"]["delta.columnMapping.mode"] == "name"
    assert metadata["configuration"][MAX_ID] == str(maximum)
    return json.loads(metadata["schemaString"])["fields"]


def rename_and_reuse(root, cmd, reader):
    sql = setup(root, cmd[0]) + snapshot(2) + (
        "update ducklake_column set end_snapshot=2 where column_id=2; "
        "insert into ducklake_column values (2,true,2,2,'display name','varchar',null,2,null); "
    )
    log = root / "_delta_log"
    assert run(cmd, sql + EXPORT) == [["needs_export"]]
    first = actions(log, 0)
    key, name = mapped(log, 0, 2)
    assert name["name"] == "display name"
    assert key["metadata"] == {FIELD_ID: 1, PHYSICAL: "id"}
    assert name["metadata"] == {FIELD_ID: 2, PHYSICAL: "label"}
    old = root / first[3]["add"]["path"]
    previous = old.read_bytes()
    sql += snapshot(3) + (
        "update ducklake_column set end_snapshot=3 where column_id=2 and end_snapshot is null; "
        "alter table ducklake_column add column initial_default varchar; "
        "insert into ducklake_column values (2,true,2,3,'label','varchar',null,3,null,'new''s'); "
    )
    assert run(cmd, sql + EXPORT) == [["needs_export"]]
    stable, replacement = mapped(log, 1, 3)
    assert stable == key and replacement["name"] == "label"
    assert replacement["metadata"][FIELD_ID] == 3
    physical = replacement["metadata"][PHYSICAL]
    assert physical.lower() != "label"
    current, = [root / a["add"]["path"] for a in actions(log, 1) if "add" in a]
    assert run(reader, f'select id, "{physical}" from read_parquet({quote(current)}) order by 1') == [
        [1, "new's"], [2, "new's"]]
    assert old.read_bytes() == previous and actions(log, 0) == first
    assert run(reader, f"select id, label from read_parquet({quote(old)}) order by 1") == [[1, "a"], [2, "b"]]

    sql += snapshot(4) + (
        "update ducklake_column set end_snapshot=4 where column_id=3; "
        "insert into ducklake_column values (0,true,2,3,'another label','varchar',null,4,null,'new''s'); "
    )
    run(cmd, sql + EXPORT)
    moved, stable = mapped(log, 2, 3)
    assert stable == key and moved["name"] == "another label" and moved["metadata"] == replacement["metadata"]
    sql += snapshot(5) + "update ducklake_column set end_snapshot=5 where column_id=3 and end_snapshot is null; "
    run(cmd, sql + EXPORT)
    assert mapped(log, 3, 3) == [key]
    before = unchanged(log)
    run(cmd, sql + snapshot(6) + "insert into ducklake_column values "
        "(2,true,2,3,'other','varchar',null,6,null,null); " + EXPORT, "reused dropped")
    assert unchanged(log) == before


def nested_changes(root, cmd):
    sql = setup(root, cmd[0]) + (
        "insert into ducklake_column values (3,true,2,3,'attrs','list',null,1,null),"
        "(1,true,2,4,'element','map',3,1,null), (1,false,2,5,'key','varchar',4,1,null),"
        "(2,true,2,6,'value','int16',4,1,null); "
    )
    log = root / "_delta_log"
    run(cmd, sql + EXPORT)
    assert actions(log, 0)[2]["protocol"] == {"minReaderVersion": 1, "minWriterVersion": 2}
    sql += snapshot(2) + (
        "update ducklake_data_file set end_snapshot=2; "
        "update ducklake_column set end_snapshot=2 where column_id in (3,6); "
        "insert into ducklake_column values (3,true,2,3,'display.attrs','list',null,2,null),"
        "(2,true,2,6,'value','int32',4,2,null); "
    )
    run(cmd, sql + EXPORT)
    field = mapped(log, 1, 6, True)[2]
    first = {"fieldPath": "element.value", "fromType": "short", "toType": "integer"}
    assert field["metadata"] == {FIELD_ID: 3, PHYSICAL: "attrs", CHANGES: [first],
                                 "delta.columnMapping.nested.ids": {
                                     "attrs.element": 4, "attrs.element.key": 5, "attrs.element.value": 6}}
    sql += snapshot(3) + (
        "update ducklake_column set end_snapshot=3 where column_id=6 and end_snapshot is null; "
        "insert into ducklake_column values (2,true,2,6,'value','int64',4,3,null); "
    )
    run(cmd, sql + EXPORT)
    field = mapped(log, 2, 6, True)[2]
    assert field["type"]["elementType"]["valueType"] == "long"
    assert field["metadata"][CHANGES] == [first, {"fieldPath": "element.value", "fromType": "integer", "toType": "long"}]
    before = unchanged(log)
    run(cmd, sql + EXPORT)
    assert unchanged(log) == before


def rewritten_before_export(root, cmd):
    # The only live file uses the new long type. The retired double never
    # appeared in Delta and requires no reader feature or conversion.
    sql = setup(root, cmd[0]) + snapshot(2) + (
        "update ducklake_data_file set begin_snapshot=2; "
        "update ducklake_column set begin_snapshot=2 where column_id=1; "
        "insert into ducklake_column values (1,true,2,1,'id','double',null,1,2); "
    )
    assert run(cmd, sql + EXPORT) == [["needs_export"]]
    commit = actions(root / "_delta_log", 0)
    assert commit[2]["protocol"] == {"minReaderVersion": 1, "minWriterVersion": 2}
    field = json.loads(commit[1]["metaData"]["schemaString"])["fields"][0]
    assert field["type"] == "long" and field["metadata"] == {}

    # A live file written before a column existed never contained its
    # intermediate double values either.
    sql = setup(root / "predates", cmd[0]) + snapshot(2) + snapshot(3) + (
        "insert into ducklake_column values (3,true,2,3,'later','double',null,2,3),"
        "(3,true,2,3,'later','int64',null,3,null); "
    )
    assert run(cmd, sql + EXPORT) == [["needs_export"]]


def guards(root, cmd):
    sql = setup(root, cmd[0]) + snapshot(2)
    for change, reason in [
        ("update ducklake_column set column_id=2147483648, column_name='bad id' where column_id=2; ",
         "invalid Delta column mapping id"),
        ("insert into ducklake_column values (3,true,2,1,'duplicate','int64',null,1,2); ",
         "discontinuous DuckLake column history"),
        ("insert into ducklake_column values (3,true,2,3,'vals','list',null,1,null); ", "invalid children"),
    ]:
        run(cmd, sql + change + EXPORT, reason)
    # A long may lose precision when converted to double.
    change = ("update ducklake_column set end_snapshot=2 where column_id=1; "
              "insert into ducklake_column values (1,true,2,1,'id','double',null,2,null); ")
    assert run(cmd, sql + change + EXPORT) == [["needs_rewrite"]]
    log = root / "_delta_log"
    assert not log.exists()
    # An add and drop within a single transaction still consumes the field id.
    reserved = sql + "insert into ducklake_column values (3,true,2,9,'transient','int64',null,2,2); "
    run(cmd, reserved + EXPORT)
    assert [f["name"] for f in mapped(log, 0, 9)] == ["id", "label"]
    before = unchanged(log)
    run(cmd, reserved + snapshot(3) + "insert into ducklake_column values "
        "(3,true,2,9,'reuse','int64',null,3,null); " + EXPORT, "reused dropped")
    assert unchanged(log) == before


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    cmd = command(args.iceblood, args.bridge, args.package)
    reader = [args.iceblood, "--no-init", "--workers", "1", "--mode", "json"]
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        rename_and_reuse(root / "rename", cmd, reader)
        nested_changes(root / "nested", cmd)
        rewritten_before_export(root / "rewritten", cmd)
        guards(root / "guards", cmd)
    print("Delta column identity, reuse, nested type history and unsafe evolution guards passed")


if __name__ == "__main__":
    main()
