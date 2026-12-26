"""Exercise configuration and reader registration with the same v2 binary."""

import os
from unittest.mock import patch

from check import build, cli, package, reference


def queries(run, folder, duck=False):
    root = str(folder).replace("'", "''")
    run("select duck_argc_of() as a, duck_argc_of(1, 'two', [3]) as b", [(0, 3)])
    run("select duck_twice(duck_configure())", [(22,)])
    run("select duck_last_arg() as a, duck_last_arg(5) as b, duck_last_arg(5, 8::bigint) as c", [(7, 7, 8)])
    run("select duck_last_arg(1, -1::bigint)", error="negative argument")
    run("select duck_null_default(-1)", error="negative argument")
    run("select duck_null_default(2) as x, duck_null_default(2, 3) as y", [(None, 3)])
    run("select sum(duck_last_arg(i)) from range(4500) t(i)", [(31500,)])
    run("select * from duck_label()", [(2, "BIGINT", "it's; quoted", -128, "TINYINT")])
    run("select * from duck_label(5, k := 2, label := 'other')", [(5, "BIGINT", "other", 2, "INTEGER")])
    run("select duck_last_arg(2, i) from range(3) t(i)", error="constant")
    conflict = "Could not choose a best candidate" if duck else "no overload"
    run("select duck_prefix({'a': 1::bigint})", error=conflict)
    run("select duck_prefix({'a': 1::bigint}, 9) as x, duck_prefix({'A': 2::bigint}, 'yes') as y", [(9, "yes")])
    for name in ("duck_first", "duck_last", "duck_exact"):
        run(f"select {name}(1)", error=conflict)
        run(f"select {name}(1, 9)", [(9,)])
    run(f"select n from duck_one_file('{root}/data.a') order by n", [(1,), (3,)])
    run("select count(*) from duck_both where n > 1", [(1,)])
    run("select n from duck_second order by n", [(11,), (13,)])
    run("with duck_both(n) as (select 7) select * from duck_both", [(7,)])
    run("select * from duck_reject", error="v2 replacement rejected")
    expected = [(1,), (3,), (11,), (13,)]
    run(f"select n from duck_files('{root}/data.*') order by n", expected)
    run(f"select n from duck_files(['{root}/data.b', '{root}/data.a']) order by n", expected)


def private_factory(binary, bridge, include, folder, platform, version):
    from check_cpp import build as build_cpp

    fixture = folder / "duck_factory.duckdb_extension"
    build_cpp(fixture, "duck_factory.cpp", ["-isystem", str(include)])
    package(fixture, platform, version)
    cli(binary, f"{bridge}={fixture}")("select 1", error="private DuckDB factory operations are unavailable")


def checks(binary, bridge, include, folder):
    import duckdb

    fixture = folder / "duck_config.duckdb_extension"
    build("duck_config.c", include, fixture)
    for path in ("data.a", "data.b"):
        (folder / path).write_bytes(b"test")
    with duckdb.connect(config={"allow_unsigned_extensions": "true", "threads": 1}) as db:
        platform = db.execute("pragma platform").fetchone()[0]
        package(fixture, platform, "v" + duckdb.__version__)
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        queries(reference(db), folder, duck=True)
    private_factory(binary, bridge, include, folder, platform, "v" + duckdb.__version__)
    with patch.dict(os.environ, ICEBLOOD_TEST_MACRO_ONLY="1"):
        cli(binary, f"{bridge}={fixture}")("select duck_answer()", [(42,)])
    run = cli(binary, f"{bridge}={fixture}", lifecycle=("duck_config", "duck_hook_1", "duck_hook_2"))
    queries(run, folder)
    root = str(folder).replace("'", "''")
    run(f"select * from duck_files('{root}/missing.*')", error="no files matched")
    (folder / "different.c").write_bytes(b"test")
    run(f"select * from duck_files(['{root}/data.a', '{root}/different.c'])",
        error="requires identical file schemas")
