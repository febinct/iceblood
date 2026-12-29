"""Check the signed delta_export path with external and inlined DuckLake deletes."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import zlib

from cpp_delta_export import CATALOG


def quoted(path):
    return "'" + str(path).replace("'", "''") + "'"


def inputs(root):
    return (
        f"copy (select i as id from range(6) x(i)) to {quoted(root / 'a.parquet')} (format parquet); "
        f"copy (select 10+i as id from range(4) x(i)) to {quoted(root / 'b.parquet')} (format parquet); "
        "copy (select pos from (values (1::bigint),(1),(4)) t(pos)) "
        f"to {quoted(root / 'deletes.parquet')} (format parquet)"
    )


def catalog(root):
    return CATALOG + (
        f"update ducklake_table set path={quoted(root)}, path_is_relative=false; "
        "insert into ducklake_snapshot values (5); "
        "insert into ducklake_snapshot_changes values (5,'deleted_from_table:2'); "
        "insert into ducklake_column values (1,true,2,1,'id','bigint',null,1,null); "
        "insert into ducklake_data_file values "
        f"(2,1,1,null,'a.parquet',true,6,{(root / 'a.parquet').stat().st_size}), "
        f"(2,2,1,null,'b.parquet',true,4,{(root / 'b.parquet').stat().st_size}); "
        "insert into ducklake_delete_file values (2,1,'deletes.parquet',true,5,null), "
        "(2,2,'expired.parquet',true,1,2), (2,3,'compacted.parquet',true,1,null); "
        "create table ducklake_inlined_delete_2(file_id bigint, row_id bigint); "
        "insert into ducklake_inlined_delete_2 values (1,4),(1,3),(2,0),(2,1),(3,100); "
    )


def verify(root):
    log, = (root / "_delta_log").glob("*.json")
    actions = [json.loads(line) for line in log.read_text().splitlines()]
    protocol = next(a["protocol"] for a in actions if "protocol" in a)
    assert "deletionVectors" in protocol["readerFeatures"] and "deletionVectors" in protocol["writerFeatures"]
    adds = {a["add"]["path"]: a["add"] for a in actions if "add" in a}
    sidecar, = root.glob("deletion_vector_*.bin")
    data = sidecar.read_bytes()
    assert data[0] == 1
    offset = 1
    paths = set()
    for name, count in (("a.parquet", 3), ("b.parquet", 2)):
        add = adds[name]
        assert json.loads(add["stats"])["tightBounds"] is False
        dv = add["deletionVector"]
        assert dv["storageType"] == "u" and dv["offset"] == offset and dv["cardinality"] == count, dv
        paths.add(dv["pathOrInlineDv"])
        length = int.from_bytes(data[offset:offset + 4], "big")
        assert length == dv["sizeInBytes"]
        blob = data[offset + 4:offset + 4 + length]
        assert blob[:4] == bytes.fromhex("d1d33964")
        offset += length + 8
        assert zlib.crc32(blob) == int.from_bytes(data[offset - 4:offset], "big")
    assert offset == len(data) and len(paths) == 1 and len(paths.pop()) == 20
    return log.read_bytes(), sidecar.name, data


# Optional independent check with the signed Delta reader in an offline
# reference environment. Iceblood itself has no DuckDB dependency.
READER = """
import duckdb, sys
cfg = dict(threads=1, autoload_known_extensions=False, autoinstall_known_extensions=False)
if sys.argv[2]:
    cfg["extension_directory"] = sys.argv[2]
db = duckdb.connect(config=cfg)
db.execute("load delta")
rows = db.execute("select id from delta_scan(?) order by id", [sys.argv[1]]).fetchall()
assert [row[0] for row in rows] == [int(x) for x in sys.argv[3:]], rows
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    parser.add_argument("--reader", help="Python executable with the reference DuckDB and signed Delta reader")
    parser.add_argument("--extension-directory", default="")
    args = parser.parse_args()
    command = [args.iceblood, "--no-init", "--workers", "1", "--mode", "json",
               "--extension", f"{args.bridge.resolve()}={args.package.resolve()}"]

    def run(sql, error=None):
        p = subprocess.run([*command, sql], text=True, capture_output=True, timeout=45)
        if error:
            assert p.returncode == 1 and error in p.stderr.lower(), (p.returncode, p.stdout, p.stderr)
        elif p.returncode:
            raise AssertionError((p.returncode, p.stdout, p.stderr))

    def readback(root, *expected):
        if args.reader:
            subprocess.run([args.reader, "-B", "-c", READER, str(root), args.extension_directory,
                            *map(str, expected)], check=True, timeout=45)

    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        run(inputs(root))
        setup = catalog(root)
        for change, error in [
            ("drop table ducklake_inlined_delete_2; create table ducklake_inlined_delete_2 as "
             "select 1 as file_id, 18446744073709551617::hugeint as row_id", "out of range"),
            ("insert into ducklake_inlined_delete_2 values (1,6)", "out of range"),
            ("insert into ducklake_inlined_delete_2 values (1,-1)", "out of range"),
            ("insert into ducklake_inlined_delete_2 values (2,null)", "non-null integer"),
            ("update ducklake_delete_file set path='*.parquet' where data_file_id=1", "single delete file"),
            ("update ducklake_delete_file set path='../other.parquet' where data_file_id=1", "relative ducklake"),
        ]:
            run(setup + change + "; from delta_export()", error)
            assert not list(root.glob("deletion_vector_*")) and not (root / "_delta_log").exists()
        run(setup + "create macro read_parquet(path) as table select 0 as pos; from delta_export()")
        first = verify(root)
        run(setup + "from delta_export()")
        assert verify(root) == first
        readback(root, 0, 2, 5, 12, 13)
        # Same cardinality, different positions. Keep the old vector for
        # historical readers and publish a new one with remove/add actions.
        run(setup + "insert into ducklake_snapshot values (6); "
            "insert into ducklake_snapshot_changes values (6,'deleted_from_table:2'); "
            "update ducklake_inlined_delete_2 set row_id=2 where file_id=2 and row_id=1; "
            "from delta_export()")
        assert (root / first[1]).read_bytes() == first[2]
        assert len(list(root.glob("deletion_vector_*.bin"))) == 2
        latest = root / "_delta_log" / "00000000000000000001.json"
        changes = [json.loads(line) for line in latest.read_text().splitlines()]
        for kind in ("remove", "add"):
            assert any(c[kind]["path"] == "b.parquet" for c in changes if kind in c)
        readback(root, 0, 2, 5, 11, 13)
    print("DuckLake deletes, Delta framing, duplicate positions and idempotent export passed")


if __name__ == "__main__":
    main()
