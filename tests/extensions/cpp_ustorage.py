"""Exercise read-only catalog callbacks through a standalone C++ package."""
from pathlib import Path
import sys
import tempfile

from check import cli
from check_cpp import build, package
from host_query import script


def checks(binary, bridge, library):
    plugin = f"{bridge}={library}"
    run = cli(binary, plugin)
    attach = "attach 'books' as shelfdb (type shelf, read_only); "
    run(attach + "select sum(id) from shelfdb.items", [(54,)])
    # A failed table lookup retries the DuckLake view without reopening the storage scan.
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory).as_posix().replace("'", "''")
        lake = f"attach 'ducklake:sqlite:{root}/lake.sqlite' as dl (data_path '{root}/data'); "
        script(binary, plugin, [
            attach + lake + "create table dl.main.ids as select 18::bigint as id",
            "create view dl.main.chosen as select id from ids",
            "select a.id from shelfdb.items a join dl.main.chosen b on a.id = b.id",
        ], [(18,)])
        run(attach + lake + "select database_name, readonly from duckdb_databases() "
            "where database_name in ('shelfdb', 'dl') order by database_name", [("dl", False), ("shelfdb", True)])
    run("attach 'ShElF:prefixed'; select sum(id) from prefixed.items", [(54,)])
    run("attach 'shelf:books' as shelfdb (type shelf); select sum(id) from shelfdb.items", [(54,)])
    run("attach 'typed' as shelfdb (type shelf, flag, off false, count 17, quoted '17', big 3000000000, "
        "tags map {'color':'blue','size':'small'}, props {'kind':'page'}); select sum(id) from shelfdb.items", [(54,)])
    run("attach 'typed' as shelfdb (type shelf, tags map {'a':'1','a':'2'})", error="duplicate storage map key")
    # Lookup-only names need the snapshot and the qualified scan overload.
    lazy = "attach 'lazy' as shelfdb (type shelf); "
    run(lazy + "select sum(id) from shelfdb.unlisted", [(273,)])
    run(lazy + "from shelfdb.blocked", error="storage lookup refused")
    run(lazy + "from shelfdb.missing", error="no such storage table")
    # Callback-less registrations delegate to native session storage.
    result = script(binary, plugin, [
        "attach ':memory:' as aux (type localstate)", "create table aux.t as select 17 as id",
        "begin", "insert into aux.t values (4)", "rollback", "select sum(id) as id from aux.t",
    ], [(17,)])
    assert "DuckDB partial:" not in result.stderr, result.stderr
    script(binary, plugin, ["attach 'nomanager::memory:' as aux", "create table aux.t as select 42 as id",
                            "from aux.t"], [(42,)])
    run("set disabled_filesystems = 'https'; attach 'shelf:https://example.invalid' as aux", error="HTTPFileSystem")
    run("attach 'file.db' as aux (type localstate)", error="requires native database storage")
    run("attach ':memory:' as aux (type localstate, read_only)", error="can't be READ_ONLY")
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
    run("attach 'no-manager' as s (type shelf)", error="invalid transaction manager")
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


def delegated_checks(binary, bridge, library):
    run = cli(binary, f"{bridge}={library}")
    run("attach 'delegate' as d (type shelf); select id from d.items order by id", [(117,), (118,), (119,)])
    run("attach 'delegate_missing' as d (type shelf); from d.items", error="native delegation marker unresolved")
    run("attach 'delegate_wrong' as d (type shelf); from d.items", error="native delegation changed the storage schema")


if __name__ == "__main__":
    binary, bridge = sys.argv[1:]
    with tempfile.TemporaryDirectory() as directory:
        for patch in (0, 1):
            library = Path(directory) / str(patch) / "cppstorage.duckdb_extension"
            library.parent.mkdir()
            build(library, "cpp_ustorage.cpp", [f"-DIB_DUCKDB_PATCH={patch}"])
            package(library, version=f"v2.0.{patch}")
            checks(binary, Path(bridge).resolve(), library)
            delegated = library.with_name("delegated.duckdb_extension")
            delegated.write_bytes(library.read_bytes())
            delegated_checks(binary, Path(bridge).resolve(), delegated)
