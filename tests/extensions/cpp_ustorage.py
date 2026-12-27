"""Exercise read-only catalog callbacks through a standalone C++ package."""
from pathlib import Path
import sys
import tempfile

from check import cli
from check_cpp import build, package


def checks(binary, bridge, library):
    run = cli(binary, f"{bridge}={library}")
    attach = "attach 'books' as shelfdb (type shelf, read_only); "
    run(attach + "select sum(id) from shelfdb.items", [(54,)])
    # Each new transaction shifts all three keys. The two scans must
    # observe a single generation, also when both cursors are live.
    changing = "attach 'changing' as shelfdb (type shelf); "
    run(changing + "select count(*) from shelfdb.items a join shelfdb.items b on a.id = b.id", [(3,)])
    run(changing + "select min(a.id) as lo, max(b.id) as hi from shelfdb.items a cross join shelfdb.items b", [(20, 22)])
    run("attach ':memory:' as shelfdb (read_only, type shelf); select sum(id) from shelfdb.items", [(54,)])
    run("attach ':memory:' as shelfdb (type absent_provider)", error="TYPE is iceberg")
    run("attach 'rollback' as shelfdb (type shelf); select sum(id) from shelfdb.items",
        error="storage rollback failed")
    for path in ("oversize", "malformed"):
        result = run(f"attach '{path}' as shelfdb (type shelf)", error="invalid default storage schema")
        assert result.stderr.count("storage detached") == 1, result.stderr
    run(attach + "use shelfdb; select i.id from items i order by id limit 1", [(17,)])
    run(attach + "show tables from shelfdb.shop", [("items",)])
    run(attach + "select is_insertable_into from information_schema.tables where table_name = 'items'", [("NO",)])
    run(attach + "describe shelfdb.items", [("id", "BIGINT", "YES", None, None, None)])
    run(attach + "select column_name from information_schema.columns where table_name = 'items'", [("id",)])
    run(attach + "attach if not exists 'broken' as shelfdb (type shelf); "
        "select count(*) from shelfdb.shop.items", [(3,)])
    run("attach 'broken' as s (type shelf)", error="rejected storage path")
    run("attach 'books' as s (type shelf, read_write)", error="can only be read")
    run(attach + "drop table shelfdb.items", error="can only be read")
    run(attach + "from shelfdb.missing", error="no such storage table")
    result = run(attach + "use shelfdb; detach shelfdb", error="current catalog")
    assert "storage detached" not in result.stderr, result.stderr
    result = run("attach 'sticky' as shelfdb (type shelf); attach or replace 'new' as shelfdb (type shelf)",
                 error="refused storage detach")
    assert result.stderr.count("storage detached") == 1, result.stderr
    result = run(attach + "attach or replace 'new' as shelfdb (type shelf); "
                 "detach shelfdb; select 1", [(1,)])
    assert result.stderr.count("storage detached") == 2, result.stderr


if __name__ == "__main__":
    binary, bridge = sys.argv[1:]
    with tempfile.TemporaryDirectory() as directory:
        for patch in (0, 1):
            library = Path(directory) / str(patch) / "cppstorage.duckdb_extension"
            library.parent.mkdir()
            build(library, "cpp_ustorage.cpp", [f"-DIB_DUCKDB_PATCH={patch}"])
            package(library, version=f"v2.0.{patch}")
            checks(binary, Path(bridge).resolve(), library)
