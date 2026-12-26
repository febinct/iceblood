"""Exercise Arrow export, import and handle lifetimes in both engines."""

from check import build, cli, package, reference


def checks(binary, bridge, include, folder):
    import duckdb

    path = folder / "duck_arrow_v2.duckdb_extension"
    sql = "select v2_arrow_roundtrip()"
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        build("duck_arrow_v2.c", include, path)
        package(path, db.execute("pragma platform").fetchone()[0], "v" + duckdb.__version__)
        db.execute("load '" + str(path).replace("'", "''") + "'")
        reference(db)(sql, [(16,)])
    cli(binary, f"{bridge}={path}")(sql, [(16,)])
    print("ok DuckDB C v2 Arrow batches", flush=True)
