"""Exercise local JSON log publication and recovery with the signed delta_export package."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from cpp_community import last_result
from cpp_delta_export import CATALOG


def command(iceblood: str, bridge: Path, package: Path) -> list[str]:
    return [iceblood, "--no-init", "--workers", "1", "--mode", "json",
            "--extension", f"{bridge.resolve()}={package.resolve()}"]


def run(cmd: list[str], sql: str, error: str | None = None) -> list:
    p = subprocess.run([*cmd, sql], text=True, capture_output=True, timeout=30)
    if error is None:
        if p.returncode == 0:
            return last_result(p.stdout)
    elif p.returncode == 1 and error.lower() in p.stderr.lower():
        return []
    raise AssertionError((sql[-300:], p.returncode, p.stdout[-400:], p.stderr[-800:], error))


def quote(path: Path) -> str:
    return "'" + str(path).replace("'", "''") + "'"


def setup(root: Path, iceblood: str) -> str:
    root.mkdir(exist_ok=True, parents=True)
    part = root / "part.parquet"
    if not part.exists():
        sql = ("copy (select 1::bigint as id, 'a'::varchar as label union all select 2::bigint, 'b'::varchar) "
               f"to {quote(part)} (format parquet)")
        subprocess.run([iceblood, "--no-init", "--workers", "1", sql], check=True,
                       stdout=subprocess.DEVNULL, timeout=30)
    return (CATALOG
            + f"update ducklake_table set path={quote(root)}, path_is_relative=false; "
            "insert into ducklake_snapshot values (1); "
            "insert into ducklake_snapshot_changes values (1,'inserted_into_table:2'); "
            "insert into ducklake_column values (1,true,2,1,'id','int64',null,1,null), "
            "(2,true,2,2,'label','varchar',null,1,null); "
            f"insert into ducklake_data_file values (2,1,1,null,'part.parquet',true,2,{part.stat().st_size}); ")


def actions(log: Path, version: int) -> list:
    return [json.loads(line) for line in (log / f"{version:020}.json").read_text().splitlines()]


def unchanged(log: Path) -> dict:
    return {f.name: (f.read_bytes(), f.stat().st_ino) for f in log.iterdir()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    cmd = command(args.iceblood, args.bridge, args.package)
    export = "select table_name, status, data_snapshot from delta_export()"
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder, "stock")
        sql = setup(root, args.iceblood)
        log = root / "_delta_log"
        assert run(cmd, sql + export) == [["inventory.stock", "needs_export", 1]]
        first = actions(log, 0)
        assert [list(action) for action in first] == [["commitInfo"], ["metaData"], ["protocol"], ["add"]]
        assert first[0]["commitInfo"]["operationParameters"]["duckLakeSnapshotId"] == "1"
        assert first[1]["metaData"]["id"] == "table"
        assert first[2]["protocol"] == {"minReaderVersion": 1, "minWriterVersion": 2}
        assert first[3]["add"]["path"] == "part.parquet"
        assert json.loads(first[3]["add"]["stats"])["numRecords"] == 2
        hint = log / "_last_checkpoint"
        checkpoint = log / f"{0:020}.checkpoint.parquet"
        assert json.loads(hint.read_text()) == {"version": 0, "size": 3}
        before = unchanged(log)
        run(cmd, sql + export)
        assert unchanged(log) == before

        hint.write_text('{"version":0,"size":4}')
        run(cmd, sql + export, "checkpoint row count mismatch")
        assert json.loads(hint.read_text()) == {"version": 0, "size": 4}
        hint.write_bytes(before[hint.name][0])
        original = checkpoint.read_bytes()
        for damage in (original[:-1], original[:8] + bytes([original[8] ^ 1]) + original[9:]):
            checkpoint.write_bytes(damage)
            run(cmd, sql + export, "checkpoint")
            assert checkpoint.read_bytes() == damage

        # Recovery after publishing JSON, and after linking the checkpoint.
        hint.unlink()
        checkpoint.unlink()
        run(cmd, sql + export)
        assert checkpoint.read_bytes() == before[checkpoint.name][0]
        hint.unlink()
        run(cmd, sql + export)
        assert json.loads(hint.read_text()) == {"version": 0, "size": 3}

        other = root / "more rows.parquet"
        other.write_bytes((root / "part.parquet").read_bytes())
        append = (sql + "insert into ducklake_snapshot values (2); "
                  "insert into ducklake_snapshot_changes values (2,'inserted_into_table:2'); "
                  f"insert into ducklake_data_file values (2,2,2,null,'more rows.parquet',true,2,{other.stat().st_size}); ")
        # Retain stats on the original add during a data-changing append.
        stats = "insert into ducklake_file_column_stats values (1,1,2,'1','2',0); "
        run(cmd, append + stats + export)
        second = actions(log, 1)
        assert len(second) == 4 and second[3]["add"]["path"] == "more%20rows.parquet"
        assert second[3]["add"]["dataChange"] is True
        assert actions(log, 0) == first
        assert json.loads(hint.read_text()) == {"version": 1, "size": 4}
        # Replaying the retained file with its original bounds is now a no-op.
        before = unchanged(log)
        run(cmd, append + export)
        assert unchanged(log) == before
        empty = (append + "insert into ducklake_snapshot values (3); "
                 "insert into ducklake_snapshot_changes values (3,'deleted_from_table:2'); "
                 "update ducklake_data_file set end_snapshot=3; ")
        run(cmd, empty + export)
        assert sorted(a["remove"]["path"] for a in actions(log, 2)[3:]) == ["more%20rows.parquet", "part.parquet"]
        assert json.loads(hint.read_text()) == {"version": 2, "size": 4}
        before = unchanged(log)
        run(cmd, empty + export)
        run(cmd, sql + export, "stale DuckLake snapshot")
        run(cmd, empty + "update ducklake_table set table_uuid='foreign'; " + export, "existing Delta log")
        assert unchanged(log) == before
        # A re-add of the same logical file cancels its own tombstone.
        readd = empty + "update ducklake_data_file set end_snapshot=null where data_file_id=1; "
        run(cmd, readd + export)
        assert json.loads(hint.read_text()) == {"version": 3, "size": 4}
        assert actions(log, 3)[3]["add"]["path"] == "part.parquet"
        before = unchanged(log)
        run(cmd, readd + export)
        assert unchanged(log) == before
        # A path stays immutable after removal, even when no active add names it.
        replacement = root / "replacement.parquet"
        copy = f"copy (select i as id, i::varchar as label from range(100) r(i)) to {quote(replacement)} (format parquet)"
        subprocess.run([args.iceblood, "--no-init", "--workers", "1", copy],
                       stdout=subprocess.DEVNULL, check=True, timeout=30)
        assert replacement.stat().st_size != other.stat().st_size
        replacement.replace(other)
        bad = (readd + f"update ducklake_data_file set end_snapshot=null, file_size_bytes={other.stat().st_size}, "
               "record_count=100 where data_file_id=2; ")
        run(cmd, bad + export, "file size changed")
        assert unchanged(log) == before
        (log / f"{1:020}.json").unlink()
        before = unchanged(log)
        run(cmd, empty + export, "missing commit")
        assert unchanged(log) == before

    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder, "stock")
        sql = setup(root, args.iceblood)
        foreign = Path(folder, "foreign")
        foreign.mkdir()
        log = root / "_delta_log"
        log.symlink_to(foreign, target_is_directory=True)
        run(cmd, sql + export, "existing Delta log")
        assert list(foreign.iterdir()) == []
        log.unlink()
        log.mkdir()
        (log / f"{0:020}.json").write_text('{"commitInfo":{}}\n')
        before = unchanged(log)
        run(cmd, sql + export, "existing Delta log")
        assert unchanged(log) == before
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        sql = setup(root, args.iceblood)
        log = root / "_delta_log"
        inline = ("create table ducklake_inlined_delete_2(file_id bigint, row_id bigint); "
                  "insert into ducklake_inlined_delete_2 values (1,0); ")
        run(cmd, sql + inline + export)
        run(cmd, sql + export)
        restored = actions(log, 1)
        assert restored[2]["protocol"]["readerFeatures"] == ["deletionVectors"]
        assert restored[3]["remove"]["deletionVector"]["cardinality"] == 1
        assert restored[4]["add"]["deletionVector"] is None
        assert json.loads((log / "_last_checkpoint").read_text()) == {"version": 1, "size": 4}
        refreshed = (sql + "update ducklake_table set table_name='renamed'; "
                     "insert into ducklake_file_column_stats values (1,1,2,'1','2',0); ")
        run(cmd, refreshed + export)
        changed = actions(log, 2)
        assert changed[1]["metaData"]["name"] == "renamed"
        assert len(changed) == 4 and changed[3]["add"]["dataChange"] is False
        assert changed[3]["add"]["modificationTime"] == restored[4]["add"]["modificationTime"]
        assert json.loads(changed[3]["add"]["stats"])["nullCount"] == {"id": 0}
        before = unchanged(log)
        run(cmd, refreshed + export)
        assert unchanged(log) == before
    print("Delta publication, recovery, ownership, protocol and metadata checks passed")


if __name__ == "__main__":
    main()
