"""Read signed delta_export's generated Parquet, history and source catalog."""

import argparse
import hashlib
import json
from pathlib import Path
import tempfile

from cpp_commit import actions, command, quote, run, setup, unchanged


REGISTRY = (
    "create table ducklake_inlined_data_tables(table_id bigint,table_name varchar,schema_version bigint); "
    "insert into ducklake_inlined_data_tables values (2,'ducklake_inlined_data_2_1',1); "
)
OLD = (
    REGISTRY
    + "create table ducklake_inlined_data_2_1(row_id bigint, begin_snapshot bigint, end_snapshot bigint, "
    "id bigint, label varchar); "
)
EXPORT = "select status, data_snapshot from delta_export()"
CHANGE = (
    "insert into ducklake_snapshot values (2); "
    "insert into ducklake_snapshot_changes values (2,'inserted_into_table:2'); "
)


def additions(root, version):
    result = []
    for action in actions(root / "_delta_log", version):
        if "add" not in action or action["add"]["path"] == "part.parquet":
            continue
        add = action["add"]
        path = root / add["path"]
        data = path.read_bytes()
        assert path.stem.endswith(hashlib.sha256(data).hexdigest())
        assert len(data) == add["size"] and add["deletionVector"] is None
        result.append((path, json.loads(add["stats"])))
    return result


def mixed(root, cmd, reader):
    sql = setup(root, cmd[0]) + CHANGE + OLD + (
        "create table ducklake_inlined_delete_2(file_id bigint, row_id bigint); "
        "insert into ducklake_inlined_delete_2 values (1,0); "
        "insert into ducklake_inlined_data_2_1 values "
    )
    rows = ["(7,1,2,10,'expired')", "(9,2,null,9,null)", "(7,2,null,7,'seven')"]
    base = sql + ",".join(rows) + "; "
    after = (
        "call delta_export(); select count(*), count(end_snapshot), "
        "(select count(*) from ducklake_data_file), (select count(*) from ducklake_inlined_data_tables) "
        "from ducklake_inlined_data_2_1"
    )
    assert run(cmd, base + after) == [[3, 1, 1, 1]]
    log = root / "_delta_log"
    first = actions(log, 0)
    assert first[0]["commitInfo"]["operationMetrics"]["numOutputRows"] == "3"
    part, = [a["add"] for a in first if "add" in a and a["add"]["path"] == "part.parquet"]
    assert part["deletionVector"]["cardinality"] == 1
    (path, stats), = additions(root, 0)
    assert stats == {"numRecords": 2, "nullCount": {"id": 0, "label": 1}}
    assert run(reader, f"select * from read_parquet({quote(path)})") == [[7, "seven"], [9, None]]
    before = unchanged(log)
    saved, inode = path.read_bytes(), path.stat().st_ino
    run(cmd, sql + ",".join(reversed(rows)) + "; " + EXPORT)
    assert unchanged(log) == before and path.stat().st_ino == inode

    # A missing generated file can be restored, a conflicting one cannot.
    path.unlink()
    run(cmd, base + EXPORT)
    assert path.read_bytes() == saved and unchanged(log) == before
    bad = saved[:-1] + b"!"
    path.write_bytes(bad)
    run(cmd, base + EXPORT, "conflicting Delta inline Parquet")
    assert path.read_bytes() == bad and unchanged(log) == before
    path.write_bytes(saved)

    deleted = base + (
        "insert into ducklake_snapshot values (3); "
        "insert into ducklake_snapshot_changes values (3,'deleted_from_table:2'); "
        "update ducklake_inlined_data_2_1 set end_snapshot=3 where row_id=9; "
    )
    assert run(cmd, deleted + EXPORT) == [["needs_export", 3]]
    (new, stats), = additions(root, 1)
    assert new != path and stats["numRecords"] == 1 and path.read_bytes() == saved
    assert run(reader, f"select * from read_parquet({quote(new)})") == [[7, "seven"]]
    assert [a["remove"]["path"] for a in actions(log, 1) if "remove" in a] == [path.name]


def physical(field):
    return field["metadata"]["delta.columnMapping.physicalName"]


def identifier(field):
    return '"' + physical(field).replace('"', '""') + '"'


def mapped_fields(root, version):
    meta, = [a["metaData"] for a in actions(root / "_delta_log", version) if "metaData" in a]
    assert meta["configuration"]["delta.columnMapping.mode"] == "name"
    return json.loads(meta["schemaString"])["fields"]


def versions(root, cmd, reader):
    sql = setup(root, cmd[0]) + CHANGE + REGISTRY + (
        "delete from ducklake_data_file; delete from ducklake_column; "
        "alter table ducklake_column add column initial_default varchar; "
        "insert into ducklake_column values "
        "(1,false,2,1,'number','int32',null,1,2,null), (2,true,2,2,'tag','varchar',null,1,2,null), "
        "(1,false,2,1,'row_id','int64',null,2,null,null), (2,true,2,3,'tag','varchar',null,2,null,null), "
        "(3,true,2,4,'end_snapshot','varchar',null,2,null,'old''s'); "
        "create table ducklake_schema_versions(table_id bigint, schema_version bigint, begin_snapshot bigint); "
        "insert into ducklake_schema_versions values (2,1,1),(2,9,2); "
        "insert into ducklake_inlined_data_tables values (2,'ducklake_inlined_data_2_9',9); "
        "create table ducklake_inlined_data_2_1(_ducklake_row_id bigint, _ducklake_begin_snapshot bigint, "
        "_ducklake_end_snapshot bigint, number integer, tag varchar); "
        "insert into ducklake_inlined_data_2_1 values (1,1,null,123,'dropped'); "
        "create table ducklake_inlined_data_2_9(_ducklake_row_id bigint, _ducklake_begin_snapshot bigint, "
        "_ducklake_end_snapshot bigint, row_id bigint, tag varchar, end_snapshot varchar); "
        "insert into ducklake_inlined_data_2_9 values (2,2,null,456,'new','visible'); "
    )
    run(cmd, sql + "update ducklake_inlined_data_2_9 set _ducklake_row_id=1; " + EXPORT, "duplicate DuckLake inlined row id")
    run(cmd, sql + "update ducklake_schema_versions set begin_snapshot=2 where schema_version=1; " + EXPORT,
        "invalid DuckLake inlined schema version")
    assert not list(root.glob("ducklake*")) and not (root / "_delta_log").exists()
    assert run(cmd, sql + EXPORT) == [["needs_export", 2]]
    files = additions(root, 0)
    assert len(files) == 2
    fields = mapped_fields(root, 0)
    assert [f["name"] for f in fields] == ["row_id", "tag", "end_snapshot"]
    projection = ", ".join(map(identifier, fields))
    rows = [run(reader, f"select {projection} from read_parquet({quote(p)})")[0] for p, _ in files]
    for path, stats in files:
        assert set(stats["nullCount"]) == set(map(physical, fields))
        ids = run(reader, f"select name, field_id from parquet_schema({quote(path)}) where column_id>0 order by column_id")
        assert ids == [[physical(f), f["metadata"]["delta.columnMapping.id"]] for f in fields], ids
    assert sorted(rows) == [[123, None, "old's"], [456, "new", "visible"]], rows
    assert len(actions(root / "_delta_log", 0)) == 5
    empty = sql + (
        "insert into ducklake_snapshot values (3); "
        "insert into ducklake_snapshot_changes values (3,'deleted_from_table:2'); "
        "update ducklake_inlined_data_2_1 set _ducklake_end_snapshot=3; "
        "update ducklake_inlined_data_2_9 set _ducklake_end_snapshot=3; "
    )
    run(cmd, empty + EXPORT)
    removes = [a["remove"]["path"] for a in actions(root / "_delta_log", 1) if "remove" in a]
    assert sorted(removes) == sorted(p.name for p, _ in files)


def typed(root, cmd, reader):
    sql = setup(root, cmd[0]) + REGISTRY + (
        "delete from ducklake_data_file; "
        "insert into ducklake_column values (3,true,2,3,'price','decimal(12,2)',null,1,null), "
        "(4,true,2,4,'items','list',null,1,null), (1,true,2,5,'element','int32',4,1,null); "
        "create table ducklake_inlined_data_2_1(row_id bigint,begin_snapshot bigint,end_snapshot bigint, "
        "id bigint,label varchar,price decimal(12,2),items integer[]); "
        "insert into ducklake_inlined_data_2_1 values (1,1,null,1,'x',-21.34,[3,null,2]), (2,1,null,2,'y',null,[]); "
    )
    run(cmd, sql + EXPORT)
    (path, _), = additions(root, 0)
    rows = run(reader, f"select id, price::varchar, to_json(items)::varchar from read_parquet({quote(path)}) order by id")
    assert rows == [[1, "-21.34", "[3,null,2]"], [2, None, "[]"]], rows


def nested(root, cmd, reader):
    base = setup(root, cmd[0]) + REGISTRY + CHANGE + (
        "delete from ducklake_data_file; "
        "insert into ducklake_column values (3,true,2,3,'item','struct',null,1,null), "
        "(1,true,2,4,'a','int32',3,1,null); "
    )
    original = unchanged(root)

    def data(shape, value):
        return (
            "create table ducklake_inlined_data_2_1(row_id bigint,begin_snapshot bigint,end_snapshot bigint, "
            f"id bigint,label varchar,item {shape}); "
            f"insert into ducklake_inlined_data_2_1 values (1,1,null,1,'x',{value}); "
        )

    for change, shape, error in [
        ("", "struct(b integer)", "nested type mismatch"),
        ("", "struct(a integer,b integer)", "nested type mismatch"),
        ("", "struct(a double)", "nested type mismatch"),
        ("insert into ducklake_column values (2,true,2,5,'b','int32',3,1,2); ",
         "struct(a integer)", "nested type mismatch"),
        ("update ducklake_column set column_type='timestamp_ns' where column_id=4; ",
         "struct(a timestamp_ns)", "cannot losslessly export nanosecond"),
    ]:
        run(cmd, base + change + data(shape, "null") + EXPORT, error)
        assert unchanged(root) == original
    required = "update ducklake_column set nulls_allowed=false where column_id=4; "
    run(cmd, base + required + data("struct(a integer)", "{'a': null}") + EXPORT,
        "null in required DuckLake field a")
    assert unchanged(root) == original
    run(cmd, base + data("struct(a integer)", "{'a': 12}") + EXPORT)
    (path, _), = additions(root, 0)
    assert run(reader, f"select item.a from read_parquet({quote(path)})") == [[12]]


def mapped_nested(root, cmd, reader):
    base = setup(root, cmd[0]) + REGISTRY + (
        "delete from ducklake_data_file; "
        "insert into ducklake_column values (3,true,2,3,'items','list',null,1,null),"
        "(1,true,2,4,'element','struct',3,1,null),(1,true,2,5,'qty','int32',4,1,null),"
        "(2,true,2,6,'note','varchar',4,1,null),(4,true,2,7,'pairs','map',null,1,null),"
        "(1,true,2,8,'value','int32',7,1,null),(2,false,2,9,'key','varchar',7,1,null); "
        "create table ducklake_inlined_data_2_1(row_id bigint, begin_snapshot bigint, end_snapshot bigint, "
        "id bigint,label varchar,items struct(qty integer, note varchar)[],pairs map(varchar, integer)); "
        "insert into ducklake_inlined_data_2_1 values "
        "(1,1,null,1,'x',[{'qty':4,'note':'dropped'},null],map(['n'],[12])),"
        "(2,1,null,2,null,[],map([],[])),(3,1,null,3,'y',null,null); "
    )
    assert run(cmd, base + EXPORT) == [["needs_export", 1]]
    (previous, _), = additions(root, 0)
    before = previous.read_bytes()
    evolved = base + CHANGE + (
        "alter table ducklake_column add column initial_default varchar; "
        "update ducklake_column set end_snapshot=2 where column_id in (5,6); "
        "insert into ducklake_column values (1,true,2,5,'units sold','int64',4,2,null,null),"
        "(2,true,2,10,'note','varchar',4,2,null,'new''s'); "
    )
    assert run(cmd, evolved + EXPORT) == [["needs_export", 2]]
    (current, _), = additions(root, 1)
    assert current != previous and previous.read_bytes() == before
    assert run(reader, f"select items[1].note from read_parquet({quote(previous)}) where id=1") == [["dropped"]]
    key, label, items, pairs = mapped_fields(root, 1)
    qty, note = items["type"]["elementType"]["fields"]
    assert qty["name"] == "units sold" and qty["type"] == "long"
    assert note["name"] == "note" and physical(note) != "note"
    ids = run(reader, f"select name, field_id from parquet_schema({quote(current)}) where field_id is not null")
    assert len(ids) == 9 and len({i for _, i in ids}) == len(ids), ids
    for f in (key, label, items, qty, note, pairs):
        assert [physical(f), f["metadata"]["delta.columnMapping.id"]] in ids, (f, ids)
    for f, children in ((items, ["element"]), (pairs, ["key", "value"])):
        nested_ids = f["metadata"]["delta.columnMapping.nested.ids"]
        for name in children:
            assert [name, nested_ids[f"{physical(f)}.{name}"]] in ids, (f, ids)
    values = identifier(items)
    attrs = identifier(pairs)
    rows = run(reader,
               f"select {values}[1].{identifier(qty)}, {values}[1].{identifier(note)}, {values}[2] is null, "
               f"len({values}), {attrs}['n'], cardinality({attrs}) "
               f"from read_parquet({quote(current)}) order by {identifier(key)}")
    assert rows == [[4, "new's", True, 2, 12, 1], [None, None, True, 0, None, 0],
                    [None, None, True, None, None, None]], rows


def guards(root, cmd, reader):
    base = setup(root, cmd[0]) + OLD + "delete from ducklake_data_file; "
    original = unchanged(root)
    insert = "insert into ducklake_inlined_data_2_1 values "
    rows = insert + "(1,1,null,3,'x'); "
    for sql, error in [
        (rows + "update ducklake_inlined_data_tables set schema_version=2; ", "invalid DuckLake inlined data table name"),
        (rows + "insert into ducklake_inlined_data_tables select * from ducklake_inlined_data_tables; ", "duplicate DuckLake"),
        (insert + "(null,1,null,3,'x'); ", "invalid or duplicate DuckLake inlined row id"),
        (insert + "(1,null,null,3,'x'); ", "invalid DuckLake inlined begin snapshot"),
        (insert + "(1,2,null,3,'x'); ", "invalid DuckLake inlined begin snapshot"),
        (insert + "(1,1,2,3,'x'); ", "invalid DuckLake inlined snapshot interval"),
        (insert + "(1,1,0,3,'x'); ", "invalid DuckLake inlined snapshot interval"),
        (rows + "alter table ducklake_inlined_data_2_1 rename column id to bogus; ", "unexpected DuckLake inlined field"),
        (CHANGE + "alter table ducklake_table add column begin_snapshot bigint; "
         "update ducklake_table set begin_snapshot=1; update ducklake_column set end_snapshot=2 where column_id=1; "
         "insert into ducklake_column values (1,true,2,3,'id','int64',null,2,null); "
         + insert + "(1,2,null,3,'x'); ", "ambiguous DuckLake inlined column history"),
        (rows + "update ducklake_column set column_type='date' where column_id=1; ", "type mismatch"),
        (insert + "(1,1,null,null,'x'); update ducklake_column set nulls_allowed=false; ", "null in required DuckLake"),
        ("insert into ducklake_inlined_data_2_1 select i,1,null,i,'x' from range(4500) r(i); "
         "set memory_limit='1MB'; ", "inlined row ids exceed Delta export memory limit"),
        (rows + "begin; ", "transaction"),
    ]:
        run(cmd, base + sql + EXPORT, error)
        assert unchanged(root) == original
    assert run(cmd, base + CHANGE + insert + "(1,1,2,3,'expired'); " + EXPORT) == [["no_data_files", 2]]
    assert unchanged(root) == original


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    cmd = command(args.iceblood, args.bridge, args.package)
    reader = [args.iceblood, "--no-init", "--workers", "1", "--mode", "json"]
    with tempfile.TemporaryDirectory() as folder:
        for check in (mixed, versions, typed, nested, mapped_nested, guards):
            check(Path(folder, check.__name__), cmd, reader)
    print("Delta inlined inserts, schema evolution, deletes, retries and guards passed")


if __name__ == "__main__":
    main()
