"""Combine remote storage, inlined inserts, positional deletes and a dropped table."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from cpp_commit import command, quote, run, setup
from cpp_delta_remote import s3
from cpp_inline import CHANGE, OLD


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    parser.add_argument("--reader")
    parser.add_argument("--extension-directory")
    args = parser.parse_args()
    cmd = command(args.iceblood, args.bridge, args.package)
    reader = [args.iceblood, "--no-init", "--workers", "1", "--mode", "json"]
    root = "inventory/storage/stock/"
    prefix = "s3://" + root
    export = "select table_name, status, data_snapshot from delta_export()"
    with s3() as store, tempfile.TemporaryDirectory() as folder:
        tmp = Path(folder)
        delete = tmp / "position.parquet"
        base = setup(tmp, args.iceblood)
        run(reader, f"copy (select 0::bigint as pos) to {quote(delete)} (format parquet)")
        part = (tmp / "part.parquet").read_bytes()
        store.files[root + "part one.parquet"] = part
        store.files[root + delete.name] = delete.read_bytes()
        source = store.files.copy()
        sql = base + CHANGE + OLD + (
            "insert into ducklake_metadata values ('data_path','s3a://inventory/'); "
            "update ducklake_schema set path='storage/'; "
            "update ducklake_table set path='stock/', path_is_relative=true; "
            f"update ducklake_data_file set path='{prefix}part one.parquet', path_is_relative=false; "
            "insert into ducklake_inlined_data_2_1 values (3,2,null,3,'inline'), (4,1,2,4,'gone'); "
            f"insert into ducklake_delete_file values (2,1,'{delete.name}',true,2,null); "
        )
        for bad, msg in [
            ("set enable_external_access=false", "external access is disabled"),
            ("update ducklake_table set path='s3://inventory@other/stock', path_is_relative=false", "invalid DuckLake bucket"),
            ("update ducklake_data_file set path='s3://inventory/storage/stock2/part one.parquet'", "outside the table root"),
            ("update ducklake_data_file set file_size_bytes=file_size_bytes+1", "size mismatch"),
            ("update ducklake_data_file set begin_snapshot=3", "invalid snapshot"),
            ("update ducklake_schema set schema_uuid=null", "schema UUID"),
            ("update ducklake_snapshot_changes set snapshot_id=4", "invalid DuckLake snapshot"),
            ("create table ducklake_inlined_delete_2 as select 1 file_id, 1 row_id, 3 begin_snapshot",
             "invalid DuckLake inlined delete snapshot"),
        ]:
            run(cmd, sql + bad + "; " + export, msg)
            assert not store.writes and store.files == source, bad
        assert run(cmd, sql + export) == [["inventory.stock", "needs_export", 2]]
        log = root + "_delta_log/"
        commit = store.files[log + "00000000000000000000.json"]
        files = {a["add"]["path"]: a["add"] for a in map(json.loads, commit.splitlines()) if "add" in a}
        assert len(files) == 2 and files["part%20one.parquet"]["deletionVector"]["cardinality"] == 1
        inline, = [k for k in files if k.startswith("ducklake_inlined_data_")]
        assert store.writes.index(("PUT", root + inline)) < store.writes.index(("PUT", log + "00000000000000000000.json"))
        assert run(reader, f"from read_parquet('{prefix}{inline}')") == [[3, "inline"]]
        before = store.files.copy()
        run(cmd, sql + export)
        assert store.files == before
        if args.reader:
            # Feed the independent reader the exact objects the server received.
            snapshot = tmp / "export"
            for key, data in store.files.items():
                path = snapshot / key.removeprefix(root)
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
            subprocess.run([args.reader, "-B", "-c", """
import duckdb, sys
cfg = dict(threads=1, autoload_known_extensions=False, autoinstall_known_extensions=False)
if sys.argv[2]:
    cfg['extension_directory'] = sys.argv[2]
db = duckdb.connect(config=cfg)
db.execute('load delta')
rows = db.execute('select * from delta_scan(?) order by id',[sys.argv[1]]).fetchall()
assert rows == [(2, 'b'), (3, 'inline')], rows
""", str(snapshot), args.extension_directory or ""], check=True, timeout=30)
        drop = "insert into ducklake_snapshot values (3); update ducklake_table set end_snapshot=3; "
        assert run(cmd, sql + drop + export) == [["inventory.stock", "removed_dropped", None]]
        assert store.files == {**source, root + inline: before[root + inline]}
    print("Mixed remote snapshot and cleanup passed")


if __name__ == "__main__":
    main()
