"""Compare v2 scalar resolution, bind/init, and aggregate bind lifetimes."""

from check import build, cli, package, reference


def queries(run):
    run("select callback_uncollated('A' collate nocase, 'café' collate noaccent) as a, "
        "callback_uncollated('A' collate nocase, 'x') = 'a' as folded", [("A", False)])
    run("select typeof(callback_missing()) as t, callback_missing() is null as missing", [("BIGINT[]", True)])
    run("select callback_identity(i), callback_identity([i, null])[1] as x from range(3) t(i) order by i",
        [(0, 0), (1, 1), (2, 2)])
    run("select callback_shift(i, 5::bigint) as a, callback_shift(i, null::bigint) as b "
        "from range(3) t(i) order by i", [(6, 30), (7, 31), (8, 32)])
    # A single-row batch still cannot make a column into a constant.
    run("select callback_shift(1::bigint, i) from range(1) t(i)", error="constant")
    for i, stage in enumerate(("bind", "init", "exec"), 1):
        run(f"select callback_shift(i, -{i}::bigint) from range(2) t(i)", error=f"rejected at {stage}")
    run("select callback_total(i) from range(0) t(i)", [(0,)])
    run("select i%3 as k, callback_total(i) from range(12001) t(i) group by i%3 order by k",
        [(k, 3 * sum(range(k, 12001, 3))) for k in range(3)])
    run("select callback_total(i - 9) from range(10) t(i)", error="rejected at update")


def checks(binary, bridge, include, folder):
    import duckdb

    fixture = folder / "duck_callbacks.duckdb_extension"
    build("duck_callbacks.c", include, fixture)
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        package(fixture, db.execute("pragma platform").fetchone()[0], "v" + duckdb.__version__)
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        queries(reference(db))
    queries(cli(binary, f"{bridge}={fixture}", lifecycle=("callbacks",)))
