"""Exercise configuration and reader registration with the same v2 binary."""

from check import build, cli, package, reference


def queries(run, folder):
    root = str(folder).replace("'", "''")
    run("select duck_argc_of() as a, duck_argc_of(1, 'two', [3]) as b", [(0, 3)])
    run("select duck_twice(duck_configure())", [(22,)])
    run(f"select n from duck_one_file('{root}/data.a') order by n", [(1,), (3,)])
    expected = [(1,), (3,), (11,), (13,)]
    run(f"select n from duck_files('{root}/data.*') order by n", expected)
    run(f"select n from duck_files(['{root}/data.b', '{root}/data.a']) order by n", expected)


def checks(binary, bridge, include, folder):
    import duckdb

    fixture = folder / "duck_config.duckdb_extension"
    build("duck_config.c", include, fixture)
    for path in ("data.a", "data.b"):
        (folder / path).write_bytes(b"test")
    with duckdb.connect(config={"allow_unsigned_extensions": "true", "threads": 1}) as db:
        package(fixture, db.execute("pragma platform").fetchone()[0], "v" + duckdb.__version__)
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        queries(reference(db), folder)
    run = cli(binary, f"{bridge}={fixture}", lifecycle=("duck_config",))
    queries(run, folder)
    root = str(folder).replace("'", "''")
    run(f"select * from duck_files('{root}/missing.*')", error="no files matched")
    (folder / "different.c").write_bytes(b"test")
    run(f"select * from duck_files(['{root}/data.a', '{root}/different.c'])",
        error="requires identical file schemas")
