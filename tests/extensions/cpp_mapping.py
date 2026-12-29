"""Export imported DuckLake files by source name and target id, preserving positions."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from cpp_commit import actions, command, quote, run, setup, unchanged


EXPORT = "from delta_export()"
MAPPING = (
    "alter table ducklake_data_file add column mapping_id bigint; "
    "update ducklake_data_file set mapping_id=0; "
    "create table ducklake_column_mapping(mapping_id bigint, table_id bigint, type varchar); "
    "insert into ducklake_column_mapping values (0,2,'map_by_name'); "
    "create table ducklake_name_mapping(mapping_id bigint, column_id bigint, source_name varchar, "
    "target_field_id bigint, parent_column bigint, is_partition boolean); "
)


def physical(fields):
    return {x["name"]: '"' + x["metadata"]["delta.columnMapping.physicalName"].replace('"', '""') + '"'
            for x in fields}


def imported(cmd, iceblood, root):
    # The virtual row position must remain distinct from both user columns.
    source = root.parent / "region=N%20Y" / "input.parquet"
    source.parent.mkdir()
    values = ("select 40-i as file_row_number, 10+i as _delta_position, 'ignored' as label, "
              "{'old name': i::bigint, 'raw': [i::bigint]} as raw_obj from range(2) r(i) order by i")
    subprocess.run([iceblood, "--no-init", "--workers", "1",
                    f"copy ({values}) to {quote(source)} (format parquet)"], check=True,
                   stdout=subprocess.DEVNULL, timeout=30)
    before = source.read_bytes()
    base = setup(root, iceblood) + MAPPING + (
        f"update ducklake_data_file set path={quote(source)},path_is_relative=false,file_size_bytes={len(before)}; "
        "insert into ducklake_column values "
        "(3,true,2,3,'obj','struct',null,1,null), (1,true,2,4,'member','int64',3,1,null), "
        "(2,true,2,5,'items','list',3,1,null), (1,true,2,6,'element','int64',5,1,null), "
        "(4,true,2,7,'where from','varchar',null,1,null), (5,true,2,8,'other','int64',null,1,null); "
        "insert into ducklake_name_mapping values "
        "(0,0,'file_row_number',1,null,false), (0,1,'raw_obj',3,null,false), "
        "(0,3,'raw',5,1,false), (0,4,'list',6,3,false), (0,2,'old name',4,1,false), "
        "(0,5,'region',7,null,true), (0,6,'_delta_position',8,null,false); "
        "create table ducklake_inlined_delete_2(file_id bigint,row_id bigint); "
        "insert into ducklake_inlined_delete_2 values (1,0); "
        "insert into ducklake_file_column_stats values (1,1,2,'200','300',0); "
    )
    for mutation, error in [
        ("update ducklake_column_mapping set table_id=3", "invalid DuckLake column mapping"),
        ("update ducklake_column_mapping set type='other'", "invalid DuckLake column mapping"),
        ("update ducklake_name_mapping set parent_column=9 where column_id=2", "unknown DuckLake name mapping parent"),
        ("update ducklake_name_mapping set parent_column=0 where column_id=2", "invalid DuckLake name mapping parent"),
        ("update ducklake_name_mapping set target_field_id=9 where column_id=2", "unknown DuckLake name mapping target"),
        ("update ducklake_name_mapping set source_name='missing' where column_id=0", "missing mapped Parquet field"),
        ("update ducklake_name_mapping set source_name='missing' where column_id=5", "missing DuckLake Hive partition"),
        ("insert into ducklake_name_mapping values (0,8,'label',1,null,false)", "duplicate DuckLake name mapping"),
        ("insert into ducklake_name_mapping values (0,8,'RAW_OBJ',2,null,false)", "duplicate DuckLake name mapping source"),
    ]:
        run(cmd, base + mutation + "; " + EXPORT, error)
        assert not (root / "_delta_log").exists()
        assert not list(root.glob("ducklake_rewrite_*.parquet"))
    assert run(cmd, base + EXPORT)[0][1] == "needs_export"
    log = root / "_delta_log"
    first = {key: value for a in actions(log, 0) for key, value in a.items()}
    add = first["add"]
    assert add["deletionVector"]["cardinality"] == 1
    stats = json.loads(add["stats"])
    assert stats["tightBounds"] is False and stats["numRecords"] == 2 and not stats.get("minValues")
    fields = json.loads(first["metaData"]["schemaString"])["fields"]
    names = physical(fields)
    nested = physical(next(x for x in fields if x["name"] == "obj")["type"]["fields"])
    rewritten = root / add["path"]
    assert rewritten.parent == root and rewritten.stat().st_size == add["size"]
    query = (f"select {names['id']}, {names['label']}, {names['obj']}.{nested['member']}, "
             f"{names['obj']}.{nested['items']}[1], {names['where from']}, {names['other']} "
             f"from read_parquet({quote(rewritten)}) order by file_row_number")
    assert run(cmd, query) == [[40, None, 0, 0, "N Y", 10], [39, None, 1, 1, "N Y", 11]]
    prior = unchanged(log)
    run(cmd, base + EXPORT)
    assert unchanged(log) == prior and source.read_bytes() == before


def legacy(cmd, iceblood, root):
    # Old maps have no is_partition. A column added later may reuse a
    # physical source name without inheriting the previous field's values.
    base = setup(root, iceblood) + MAPPING + (
        "alter table ducklake_name_mapping drop column is_partition; "
        "insert into ducklake_name_mapping values (0,0,'id',1,null),(0,1,'label',2,null); "
    )
    run(cmd, base + EXPORT)
    log = root / "_delta_log"
    old = next(a["add"] for a in actions(log, 0) if "add" in a)
    original = (root / old["path"]).read_bytes()
    sql = base + (
        "insert into ducklake_snapshot values (2); "
        "insert into ducklake_snapshot_changes values (2,'altered_table:2'); "
        "update ducklake_column set end_snapshot=2 where column_id=2; "
        "alter table ducklake_column add column initial_default varchar; "
        "insert into ducklake_column values (2,true,2,3,'label','varchar',null,2,null,'l''été'); "
    )
    run(cmd, sql + EXPORT)
    latest = {key: value for a in actions(log, 1) for key, value in a.items()}
    names = physical(json.loads(latest["metaData"]["schemaString"])["fields"])
    new_file = quote(root / latest["add"]["path"])
    assert run(cmd, f"select {names['id']}, {names['label']} from read_parquet({new_file}) order by 1") == [
        [1, "l'été"], [2, "l'été"]]
    assert latest["remove"]["path"] == old["path"] and (root / old["path"]).read_bytes() == original


def nanoseconds(cmd, iceblood, root):
    root.mkdir()
    source = root / "part.parquet"
    values = ("select make_timestamp_ns(123456789+i) as stamp, "
              "{'value': make_timestamp_ns(777+i)} as payload from range(2) r(i)")
    subprocess.run([iceblood, "--no-init", "--workers", "1",
                    f"copy ({values}) to {quote(source)} (format parquet)"], check=True,
                   stdout=subprocess.DEVNULL, timeout=30)
    base = setup(root, iceblood) + MAPPING + (
        "update ducklake_column set column_type='timestamp_ns' where column_id=1; "
        "update ducklake_column set column_type='struct' where column_id=2; "
        "insert into ducklake_column values (1,true,2,3,'nested','timestamp_ns',2,1,null); "
    )
    for mapping, field in [
        ("(0,0,'stamp',1,null,false)", "id"),
        ("(0,0,'payload',2,null,false),(0,1,'value',3,0,false)", "nested"),
    ]:
        sql = base + f"insert into ducklake_name_mapping values {mapping}; "
        run(cmd, sql + EXPORT, f"cannot losslessly export nanosecond DuckLake field {field}")
        assert not (root / "_delta_log").exists()
        assert not list(root.glob("ducklake_rewrite_*.parquet"))


def limits(cmd, iceblood, root):
    root.mkdir()
    part = quote(root / "part.parquet")
    run([iceblood, "--no-init", "--workers", "1", "--mode", "json"],
        f"copy (select 0::bigint as id,'x' as label from range(20000)) to {part} (format parquet)")
    sql = setup(root, iceblood) + MAPPING + (
        "update ducklake_data_file set record_count=20000; "
        "insert into ducklake_name_mapping values (0,0,'id',1,null,false),(0,1,'label',2,null,false); "
    )
    run(cmd, sql + "set memory_limit='1MB'; " + EXPORT, "Delta rewrite exceeds memory limit")
    run(cmd, sql + "alter table ducklake_column add column initial_default varchar; "
        "insert into ducklake_column values (3,true,2,3,'added','timestamp_ns',null,1,null,"
        "'2026-01-01 00:00:00.000000123'); " + EXPORT, "cannot losslessly export nanosecond")
    assert not (root / "_delta_log").exists()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    cmd = command(args.iceblood, args.bridge, args.package)
    with tempfile.TemporaryDirectory() as folder:
        imported(cmd, args.iceblood, Path(folder, "external"))
        legacy(cmd, args.iceblood, Path(folder, "local"))
        limits(cmd, args.iceblood, Path(folder, "limits"))
        nanoseconds(cmd, args.iceblood, Path(folder, "nanos"))
    print("Delta imported name maps, nested fields, partitions, row positions and historical defaults matched")


if __name__ == "__main__":
    main()
