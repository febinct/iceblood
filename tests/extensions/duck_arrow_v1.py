"""Run identical Arrow query and ownership checks in DuckDB and Iceblood."""

from check import build, cli, reference


def checks(binary, bridge, include, folder, platform):
    import duckdb
    from check_v1 import package

    path = folder / "duck_arrow_v1.duckdb_extension"
    build("duck_arrow_v1.c", include, path)
    package(path, platform, "v1.5.6")
    sql = "select v1_arrow_sum(n) from (values (0::bigint), (4), (4101)) t(n) order by n"
    expected = [(0,), (6,), (sum(range(4101)) - 2048,)]
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        db.execute("load '" + str(path).replace("'", "''") + "'")
        reference(db)(sql, expected)
    cli(binary, f"{bridge}={path}")(sql, expected)
    print("ok DuckDB C v1 Arrow queries", flush=True)
