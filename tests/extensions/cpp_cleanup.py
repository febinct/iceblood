"""Exercise dropped DuckLake table cleanup with the signed delta_export package."""

import argparse
import os
from pathlib import Path
import tempfile

from cpp_commit import command, quote, run, setup, unchanged


EXPORT = "from delta_export()"
DROP = "insert into ducklake_snapshot values (3); update ducklake_table set end_snapshot=3; "
SELECTED = "from delta_export(schemas := ['INVENTORY'])"
OTHER = "insert into ducklake_schema values (3,'other','s3',null,true,null); "


def exercise(cmd, iceblood, folder):
    root = folder / "stock"
    sql = setup(root, iceblood)
    original = unchanged(root)
    log = root / "_delta_log"
    inline = ("create table ducklake_inlined_delete_2(file_id bigint, row_id bigint); "
              "insert into ducklake_inlined_delete_2 values (1,0); ")
    run(cmd, sql + inline + EXPORT)
    run(cmd, sql + EXPORT)
    sidecar, = root.glob("deletion_vector_*.bin")
    assert sidecar.is_file()
    before = unchanged(log)
    dropped = sql + DROP
    for query, error in [
        ("explain select * " + EXPORT, "standalone"),
        ("select * " + EXPORT + " where false", "standalone"),
        ("select missing_column " + EXPORT, "missing_column"),
        ("begin; " + EXPORT, "transaction"),
        ("begin transaction read only; " + EXPORT, "reading only"),
        ("set enable_external_access=false; " + EXPORT, "external access is disabled"),
        ("update ducklake_table set table_uuid='other'; " + EXPORT, "dropped table"),
        ("update ducklake_schema set schema_uuid='other'; " + EXPORT, "dropped table"),
        ("update ducklake_table set table_uuid=null; " + EXPORT, "dropped table"),
        ("update ducklake_table set end_snapshot=1; " + EXPORT, "dropped table"),
        ("update ducklake_table set end_snapshot=4; " + EXPORT, "dropped table"),
    ]:
        run(cmd, dropped + query, error)
        assert unchanged(log) == before and sidecar.exists(), query

    # Neither expired metadata nor a schema directory proves a drop.
    expired = ("delete from ducklake_table; "
               f"update ducklake_schema set path={quote(folder)}, path_is_relative=false; ")
    assert run(cmd, dropped + expired + EXPORT) == []
    assert unchanged(log) == before

    # A live table outside the selection protects its physical root, even
    # under another scheme or through a symlink. Renames protect its id.
    alias = folder / "alias"
    alias.symlink_to(root, target_is_directory=True)
    for name in (root, root.as_uri(), alias):
        live = f"insert into ducklake_table values (3,4,'live','live',{quote(name)},false,null); "
        assert run(cmd, dropped + OTHER + live + SELECTED) == []
        assert unchanged(log) == before
    for identity in ("2,'live','other'", "4,'live','table'"):
        live = f"insert into ducklake_table values (3,{identity},null,true,null); "
        assert run(cmd, dropped + OTHER + live + SELECTED) == []
        assert unchanged(log) == before
    for gone, live, filesystem in [
        ("s3a://bucket/stock", "s3://bucket/stock", "S3FileSystem"),
        ("az://data/stock", "abfss://data@account.dfs.core.windows.net/stock", "AzureFileSystem"),
    ]:
        shared = (f"update ducklake_table set path={quote(gone)}; "
                  f"insert into ducklake_table values (3,4,'live','live',{quote(live)},false,null); "
                  f"set disabled_filesystems='{filesystem}'; ")
        assert run(cmd, dropped + OTHER + shared + SELECTED) == []
    run(cmd, dropped + f"update ducklake_table set path={quote(alias)}; " + EXPORT, "dropped table")
    run(cmd, dropped + f"update ducklake_table set path={quote(root / '..' / root.name)}; " + EXPORT,
        "dropped table")
    assert unchanged(log) == before
    live = "insert into ducklake_table values (3,4,'live','live',null,true,null); "
    for selection in ("tables := ['live']", "schemas := ['other']"):
        assert run(cmd, dropped + OTHER + live + f"select table_name from delta_export({selection})") == [
            ["other.live"]
        ]
        assert unchanged(log) == before

    # A valid head cannot authorize an older foreign commit or checkpoint.
    for name, bad in [(f"{0:020}.json", before[f"{0:020}.json"][0].replace(
            b'"duckLakeTableUuid":"table"', b'"duckLakeTableUuid":"alien"')),
            (f"{0:020}.checkpoint.parquet", before[f"{1:020}.checkpoint.parquet"][0]),
            ("_last_checkpoint", b'{"version":1,"size":99}')]:
        target = log / name
        assert bad != before[name][0]
        target.write_bytes(bad)
        altered = unchanged(log)
        run(cmd, dropped + EXPORT, "dropped table")
        assert unchanged(log) == altered and sidecar.exists()
        target.write_bytes(before[name][0])
    target = log / f"{0:020}.json"
    elsewhere = folder / "commit.json"
    target.rename(elsewhere)
    target.symlink_to(elsewhere)
    run(cmd, dropped + EXPORT, "dropped table")
    assert target.is_symlink() and elsewhere.read_bytes() == before[target.name][0]
    target.unlink()
    elsewhere.rename(target)

    # A held publication lock must also exclude cleanup.
    if os.name == "posix":
        import fcntl

        fd = os.open(log, os.O_RDONLY)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            run(cmd, dropped + EXPORT, "lock Delta log")
            assert unchanged(log) == before
        finally:
            os.close(fd)

    # Only referenced content-addressed sidecars and exact owned log files go.
    unrelated = root / "deletion_vector_00000000-0000-8000-8000-000000000000.bin"
    unrelated.write_bytes(b"other")
    nested = log / "subdir"
    nested.mkdir()
    sentinel = nested / f"{0:020}.json"
    sentinel.write_bytes(b"keep")
    notes = log / "notes.json"
    notes.write_bytes(b"unrelated")
    old = f"insert into ducklake_table values (1,5,'stale','older',{quote(root)},false,2); "
    # Conflicting historical rows in an unselected schema are irrelevant.
    outside = (OTHER + "insert into ducklake_table values "
               "(3,8,'a','a','s3://blocked/place',false,2), (3,9,'b','b','s3://blocked/place',false,2); "
               "set disabled_filesystems='S3FileSystem'; ")
    assert run(cmd, dropped + old + outside + SELECTED) == [
        ["inventory.stock", "removed_dropped", None, "Table was dropped in DuckLake; its Delta log was removed",
         f"Removed {log}"]
    ]
    assert not sidecar.exists() and unrelated.read_bytes() == b"other"
    assert set(log.iterdir()) == {notes, nested}
    assert sentinel.read_bytes() == b"keep" and notes.read_bytes() == b"unrelated"
    part = root / "part.parquet"
    assert (part.read_bytes(), part.stat().st_ino) == original[part.name]
    assert run(cmd, dropped + EXPORT) == []


def preflight(cmd, iceblood, folder):
    root = folder / "first"
    sql = setup(root, iceblood)
    run(cmd, sql + EXPORT)
    other = folder / "second"
    other_log = other / "_delta_log"
    other_log.mkdir(parents=True)
    (other_log / f"{0:020}.json").write_bytes(b"{}")
    log = root / "_delta_log"
    before = unchanged(log), unchanged(other_log)
    extra = f"insert into ducklake_table values (1,5,'second','other',{quote(other)},false,3); "
    run(cmd, sql + DROP + extra + EXPORT, "dropped table")
    assert (unchanged(log), unchanged(other_log)) == before
    # A failure after deleting the checkpoint and hint leaves a replayable prefix.
    (log / "_last_checkpoint").unlink()
    (log / f"{0:020}.checkpoint.parquet").unlink()
    assert run(cmd, sql + DROP + "select status " + EXPORT) == [["removed_dropped"]]
    assert not list(log.iterdir())


def schema_history(cmd, iceblood, folder):
    root = folder / "original" / "stock"
    base = setup(root, iceblood)
    run(cmd, base + EXPORT)
    later = folder / "moved" / "stock"
    other = setup(later, iceblood)
    run(cmd, other + EXPORT)
    kept = unchanged(later / "_delta_log")
    # The present schema has the same identity but moved after the drop.
    history = (base + DROP + "update ducklake_table set path='stock',path_is_relative=true; "
               f"update ducklake_schema set path={quote(later.parent)},path_is_relative=false; "
               f"insert into ducklake_schema values (1,'old','schema',{quote(root.parent)},false,4); "
               "insert into ducklake_snapshot values (4); ")
    assert run(cmd, history + "select table_name,status " + EXPORT) == [["old.stock", "removed_dropped"]]
    assert unchanged(later / "_delta_log") == kept and not list((root / "_delta_log").iterdir())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    cmd = command(args.iceblood, args.bridge, args.package)
    with tempfile.TemporaryDirectory() as folder:
        exercise(cmd, args.iceblood, Path(folder).resolve())
        preflight(cmd, args.iceblood, Path(folder).resolve())
        schema_history(cmd, args.iceblood, Path(folder).resolve())
    print("Delta dropped-table ownership, selection, locking and retry checks passed")


if __name__ == "__main__":
    main()
