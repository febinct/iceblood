"""Compare the Parquet state of a signed delta_export with the Delta commit."""

import argparse
import json
from pathlib import Path
import tempfile

from cpp_commit import actions as commit_actions, command, run, setup


INLINE = (
    "create table ducklake_inlined_delete_2 as "
    "select data_file_id as file_id, 0::bigint as row_id from ducklake_data_file where table_id = 2; "
)


def checkpoint_sql(path):
    escaped = str(path).replace("'", "''")
    return (
        'select to_json(protocol)::varchar as p, to_json(metaData)::varchar as m, '
        'to_json("add")::varchar as a, to_json("remove")::varchar as r, commitInfo is null as c '
        f"from read_parquet('{escaped}')"
    )


def check_checkpoint(root, read, deleted):
    log = root / "_delta_log"
    assert json.loads((log / "_last_checkpoint").read_text()) == {"version": 0, "size": 3}
    actions = {key: value for action in commit_actions(log, 0) for key, value in action.items()}
    rows = read(checkpoint_sql(log / "00000000000000000000.checkpoint.parquet"))
    assert len(rows) == 3, rows
    decoded = []
    for p, m, a, r, c in rows:
        assert r is None and c and sum(x is not None for x in (p, m, a)) == 1, rows
        decoded.append([json.loads(v) if v is not None else None for v in (p, m, a)])
    features = ["deletionVectors"] if deleted else None
    protocol = {
        "minReaderVersion": 3 if deleted else 1,
        "minWriterVersion": 7 if deleted else 2,
        "readerFeatures": features,
        "writerFeatures": features,
    }
    metadata = actions["metaData"]
    assert metadata["configuration"] == ({"delta.enableDeletionVectors": "true"} if deleted else {})
    assert metadata["format"] == {"provider": "parquet", "options": {}}
    assert metadata["partitionColumns"] == []
    add = {"deletionVector": None, **actions["add"]}
    assert add["path"] == "part.parquet" and add["size"] == (root / add["path"]).stat().st_size
    assert json.loads(add["stats"])["numRecords"] == 2
    if deleted:
        assert add["deletionVector"]["storageType"] == "u" and add["deletionVector"]["cardinality"] == 1
    else:
        assert add["deletionVector"] is None
    assert decoded == [[protocol, None, None], [None, metadata, None], [None, None, add]], decoded


def check_tombstones(root, base, export, reader, deleted):
    log = root / "_delta_log"
    # When a DV is removed the same physical path has two logical file IDs.
    # Without a DV, remove the entire table's last file instead.
    change = ("insert into ducklake_snapshot values (2); "
              "insert into ducklake_snapshot_changes values (2,'deleted_from_table:2'); ")
    if not deleted:
        change += "update ducklake_data_file set end_snapshot=2; "
    run(export, base + change + "from delta_export()")
    first = commit_actions(log, 1)
    removed, = [a["remove"] for a in first if "remove" in a]
    assert removed["path"] == "part.parquet"
    assert (removed["deletionVector"] is not None) == deleted

    def check_files(version, adds):
        path = log / f"{version:020}.checkpoint.parquet"
        rows = run(reader, checkpoint_sql(path))
        assert len(rows) == 3 + len(adds), rows
        assert [json.loads(a) for _, _, a, _, _ in rows if a] == adds
        assert [json.loads(r) for _, _, _, r, _ in rows if r] == [removed]
        assert all(c and sum(v is not None for v in (p, m, a, r)) == 1 for p, m, a, r, c in rows)

    check_files(1, [a["add"] for a in first if "add" in a])
    if deleted:
        # Refresh statistics, then retain this exact add across a metadata-only
        # commit. Reconstructing its time or dataChange would alter the snapshot.
        stats = base + change + "insert into ducklake_file_column_stats values (1,1,2,'1','2',0); "
        run(export, stats + "from delta_export()")
        refreshed, = [a["add"] for a in commit_actions(log, 2) if "add" in a]
        assert refreshed["dataChange"] is False
        run(export, stats + "update ducklake_table set table_name='renamed'; from delta_export()")
        assert not any("add" in a or "remove" in a for a in commit_actions(log, 3))
        check_files(3, [refreshed])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    export = command(args.iceblood, args.bridge, args.package)
    reader = [args.iceblood, "--no-init", "--workers", "1", "--mode", "json"]

    for deleted in (False, True):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            base = setup(root, args.iceblood)
            query = base + (INLINE if deleted else "") + "from delta_export()"
            run(export, query)
            check_checkpoint(root, lambda sql: run(reader, sql), deleted)
            check_tombstones(root, base, export, reader, deleted)
    print("Delta checkpoints preserved active files, deletion vectors and removal tombstones")


if __name__ == "__main__":
    main()
