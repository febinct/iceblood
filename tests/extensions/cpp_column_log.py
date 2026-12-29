"""Exercise mapping upgrades, feature retention, replay and cleanup through delta_export."""

import argparse
import json
from pathlib import Path
import tempfile

from cpp_checkpoint import INLINE, checkpoint_sql
from cpp_commit import actions, command, quote, run, setup, unchanged
from cpp_delta_remote import s3


EXPORT = "select status from delta_export()"
MAX_ID = "delta.columnMapping.maxColumnId"
MODE = "delta.columnMapping.mode"
FIELD_ID = "delta.columnMapping.id"
FEATURES = {"columnMapping", "deletionVectors", "typeWidening"}


def snapshot(number):
    return (f"insert into ducklake_snapshot values ({number}); "
            f"insert into ducklake_snapshot_changes values ({number}, 'altered_table:2'); ")


def mapped_state(reader, log, version):
    commit = actions(log, version)
    metadata = commit[1]["metaData"]
    protocol = commit[2]["protocol"]
    assert (protocol["minReaderVersion"], protocol["minWriterVersion"]) == (3, 7)
    assert protocol["readerFeatures"] == protocol["writerFeatures"]
    assert sorted(protocol["readerFeatures"]) == sorted(FEATURES)
    config = metadata["configuration"]
    maximum = int(config[MAX_ID])
    assert config == {MODE: "name", MAX_ID: str(maximum), "delta.enableDeletionVectors": "true",
                      "delta.enableTypeWidening": "true"}
    rows = run(reader, checkpoint_sql(log / f"{version:020}.checkpoint.parquet"))
    assert json.loads(rows[0][0]) == protocol and json.loads(rows[1][1]) == metadata
    assert json.loads((log / "_last_checkpoint").read_text()) == {"version": version, "size": len(rows)}
    return maximum, json.loads(metadata["schemaString"])["fields"], rows[2:]


def reject_bad_history(cmd, log, sql, dropped):
    # Even if the head is intact, its interpretation depends on earlier identities.
    for version, damage in [(1, "mode"), (1, "writer"), (1, "duplicate"), (1, "id"),
                            (2, "decrease"), (2, "downgrade"), (2, "snapshot")]:
        path = log / f"{version:020}.json"
        original = path.read_bytes()
        commit = actions(log, version)
        metadata = commit[1]["metaData"]
        config = metadata["configuration"]
        protocol = commit[2]["protocol"]
        if damage == "mode":
            config[MODE] = "id"
        elif damage == "writer":
            protocol["writerFeatures"].remove("columnMapping")
        elif damage == "duplicate":
            for features in ("readerFeatures", "writerFeatures"):
                protocol[features].append("columnMapping")
        elif damage == "id":
            schema = json.loads(metadata["schemaString"])
            first, second = schema["fields"]
            second["metadata"][FIELD_ID] = first["metadata"][FIELD_ID]
            metadata["schemaString"] = json.dumps(schema, separators=(",", ":"))
        elif damage == "decrease":
            config[MAX_ID] = str(int(config[MAX_ID]) - 1)
        elif damage == "downgrade":
            for features in ("readerFeatures", "writerFeatures"):
                protocol[features].remove("deletionVectors")
            del config["delta.enableDeletionVectors"]
        else:
            commit[0]["commitInfo"]["operationParameters"]["duckLakeSnapshotId"] = "1"
        path.write_text("".join(json.dumps(a, separators=(",", ":")) + "\n" for a in commit))
        bad = unchanged(log)
        run(cmd, sql + EXPORT, "existing Delta log")
        run(cmd, dropped + EXPORT, "dropped table")
        assert unchanged(log) == bad, damage
        path.write_bytes(original)


def race(cmd, root, sql):
    # Replace a non-tip JSON after schema selection or after preflight.
    # The version number, latest commit and reconstructed schema never change.
    prefix = "inventory/stock"
    first = f"{prefix}/_delta_log/{0:020}.json"
    query = sql.replace(quote(root), f"'s3://{prefix}'") + EXPORT

    class ReplacedHistory(dict):
        reads = 0

        def get(self, key, default=None):
            if key == first:
                self.reads += 1
                if self.reads == replace_at:
                    self[key] += b"\n"
            return super().get(key, default)

    with s3() as store:
        files = {f"{prefix}/{p.relative_to(root).as_posix()}": p.read_bytes()
                 for p in root.rglob("*") if p.is_file()}
        for replace_at, stage in ((2, "schema selection"), (3, "preflight")):
            store.files = ReplacedHistory(files)
            store.writes.clear()
            run(cmd, query, f"log changed after {stage}")
            assert store.files == {**files, first: files[first] + b"\n"}
            assert all(key.endswith("/.iceblood.lock") for _, key in store.writes)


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
        log = root / "_delta_log"
        part = root / "part.parquet"
        run(reader, "copy (select i::integer as id, 'a' as label from range(2) t(i)) "
                    f"to {quote(part)} (format parquet)")
        source = part.read_bytes()
        sql = setup(root, args.iceblood) + "update ducklake_column set column_type='int32' where column_id=1; "
        assert run(cmd, sql + EXPORT) == [["needs_export"]]
        assert actions(log, 0)[2]["protocol"] == {"minReaderVersion": 1, "minWriterVersion": 2}
        original = unchanged(log)
        sql += snapshot(2) + (
            "update ducklake_column set end_snapshot=2; "
            "insert into ducklake_column values (1,true,2,1,'id','int64',null,2,null), "
            "(2,true,2,2,'display label','varchar',null,2,null); "
        )
        assert run(cmd, sql + INLINE + EXPORT) == [["needs_export"]]
        maximum, fields, rows = mapped_state(reader, log, 1)
        assert [f["name"] for f in fields] == ["id", "display label"]
        assert max(f["metadata"][FIELD_ID] for f in fields) <= maximum
        assert fields[0]["metadata"]["delta.typeChanges"] == [{"fromType": "integer", "toType": "long"}]
        active, = [json.loads(a) for _, _, a, _, _ in rows if a]
        assert active["deletionVector"]["cardinality"] == 1
        before = unchanged(log)
        run(cmd, sql + INLINE + EXPORT)
        assert unchanged(log) == before

        sql += snapshot(3) + (
            "update ducklake_column set end_snapshot=3 where column_id=2 and end_snapshot is null; "
            "update ducklake_data_file set end_snapshot=3; "
        )
        assert run(cmd, sql + EXPORT) == [["needs_export"]]
        retained, live, rows = mapped_state(reader, log, 2)
        assert retained == maximum and len(live) == 1
        assert live[0]["metadata"][FIELD_ID] == fields[0]["metadata"][FIELD_ID]
        assert all(a is None and r for _, _, a, r, _ in rows)
        assert any(json.loads(r)["deletionVector"] == active["deletionVector"] for _, _, _, r, _ in rows)
        assert all(unchanged(log)[k] == original[k] for k in original if k != "_last_checkpoint")

        checkpoint = log / f"{2:020}.checkpoint.parquet"
        expected = checkpoint.read_bytes()
        checkpoint.unlink()
        (log / "_last_checkpoint").unlink()
        run(cmd, sql + EXPORT)
        assert checkpoint.read_bytes() == expected
        race(cmd, root, sql)
        dropped = sql + snapshot(4) + "update ducklake_table set end_snapshot=4; "
        reject_bad_history(cmd, log, sql, dropped)
        assert run(cmd, dropped + EXPORT) == [["removed_dropped"]]
        assert not list(log.iterdir()) and not list(root.glob("deletion_vector_*.bin"))
        assert part.read_bytes() == source
    print("Mapped Delta history, checkpoint recovery, concurrent replacement and cleanup passed")


if __name__ == "__main__":
    main()
