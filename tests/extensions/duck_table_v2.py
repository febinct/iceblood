"""Run one unstable C v2 table extension in DuckDB and Iceblood."""

import os
from unittest.mock import patch

from check import build, cli, package, reference


def queries(run, duck=False):
    run("select * from duck_scan(option63 := 5)", [(12,), (13,)])
    run("select * from duck_scan()", [(7,), (8,)])
    run("select * from duck_scan(delta := 4)", [(4,), (5,)])
    run("select xs[1] from duck_scan(2, 3, detail := 1)", [(3,), (None,)])
    run("prepare p as select xs[1] from duck_scan($1, detail := $2); execute p(2, 1)", [(7,), (None,)])
    run("select * from duck_scan(1 + 2)", [(7,), (8,), (9,)])
    run("select * from duck_scan(null::bigint)", [])
    run("select * from duck_scan(2, delta = null::bigint)", [(0,), (1,)])
    run("select x, typeof(y) as t, length(y) as n, y[1] as a, y[2] as b "
        "from duck_scan(4, DETAIL := 1, delta := -3) as t(x, y) order by x",
        [(-3, "BIGINT[]", 2, -3, None), (-2, "BIGINT[]", 0, None, None),
         (-1, "BIGINT[]", None, None, None), (0, "BIGINT[]", 2, 0, None)])
    # Project only the second declared column, across several short chunks.
    run("select length(xs) as n, xs[1] as a from duck_scan(9100, detail => 1) limit 3 offset 9001",
        [(0, None), (None, None), (2, 9010)])
    run('select sum("row id") as k, count(xs) as n, sum(xs[1]) as a, count(xs[2]) as b '
        'from duck_scan(9012, detail := 1)',
        [(sum(range(7, 9019)), 9012 - 1802, sum(i+7 for i in range(9012) if i % 5 not in (1, 2)), 0)])
    run('select l."row id" as k, r.xs[1] as v from duck_scan(3) l '
        'join duck_scan(4, delta := 6, detail := 1) r on l."row id" = r."row id" order by k',
        [(7, None), (8, None), (9, 9)])

    # The registration's first shape is VARCHAR[], while duck_scan binds BIGINT[].
    run("select * from duck_items(['café', null, '', 'abcdefghijklmnop'], prefix := 1)", [(6,), (None,), (1,), (17,)])
    run("select * from duck_items(prefix := 2, words := ['abc'])", [(5,)])
    run("select * from duck_items([]::varchar[], prefix := 0)", [])
    run("select * from duck_items(null::varchar[], prefix := 0)", [])
    for call, duck_error, host_error in [
        ("duck_scan(n := 2)", "Invalid named parameter", "no overload"),
        ("duck_scan(2, 3, delta := 5)", "already been provided", "no overload"),
        ("duck_scan(2, delta := 3, DELTA := 5)", "Duplicate named argument", "duplicate argument"),
        ("duck_items(prefix := 0)", "No function matches", "no overload"),
        ("duck_items(['abc'])", "No function matches", "no overload"),
    ]:
        run("select * from " + call, error=duck_error if duck else host_error)

    run("select * from duck_scan(-4) limit 0", [])
    run("select * from duck_scan(-5) limit 1", [(7,)])
    for n, stage in enumerate(("bind", "global init", "local init", "fetch", "fetch"), 1):
        run(f"select * from duck_scan(-{n})", error=f"rejected at {stage}")


def checks(binary, bridge, include, folder):
    import duckdb

    fixture = folder / "duck_table_v2.duckdb_extension"
    build("duck_table_v2.c", include, fixture)
    load = "load '" + str(fixture).replace("'", "''") + "'"
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        package(fixture, db.execute("pragma platform").fetchone()[0])
        db.execute(load)
        queries(reference(db), duck=True)

    run = cli(binary, f"{bridge}={fixture}", lifecycle=("duck_scan", "duck_items"))
    queries(run)
    skipped = run("select duck_defaulted()", error="there is no function duck_defaulted")
    if "DuckDB partial: duck_table_v2: duck_defaulted:" not in skipped.stderr:
        raise AssertionError(skipped.stderr)
    # No speculative binding on load. A rebind with a renamed column must
    # release the new states and fail before the first fetch.
    for result, counts in [
        (run("select 1", [(1,)]), "0 bind, 0 open, 0 fetch"),
        (run("select * from duck_scan(-6)", error="extension table schema changed"), "2 bind, 1 open, 0 fetch"),
        (run("select * from duck_scan(0)", []), "2 bind, 1 open, 1 fetch"),
    ]:
        if counts not in result.stderr:
            raise AssertionError(f"{result.args!r}\nexpected {counts}\n{result.stderr}")

    # A bad return type fails on the second table, a bad default order on the first.
    for kind, duck_error, host_error, owners in [
        ("return", "return type", "return type", ("duck_scan", "duck_items")),
        ("order", "default values", "required DuckDB parameter follows a default", ("duck_scan",)),
    ]:
        with patch.dict(os.environ, ICEBLOOD_TEST_BAD_TABLE=kind):
            with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
                reference(db)(load, error=duck_error)
            cli(binary, f"{bridge}={fixture}", lifecycle=owners)("select 1", error=host_error)
