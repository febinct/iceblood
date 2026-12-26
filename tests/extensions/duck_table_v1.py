"""Stable C table functions with bind-time result schemas."""

import duckdb

from check import build, cli, reference
from check_v1 import package


def queries(run):
    run("select * from stable_rows(1 + 2) order by seq", [(0,), (1,), (2,)])
    run("select seq from stable_rows(null::bigint)", [])
    run("prepare p as select renamed from stable_rows($1, heading := $2) order by renamed; "
        "execute p(2, 'renamed')", [(0,), (1,)])
    run("select missing, payload.score from stable_rows(1, heading := null::varchar, offsets := null::bigint[])",
        [(0, -7)])
    run('select "row id", payload.score, payload.words[1], payload.words[2] '
        'from stable_rows(3, OFFSETS => [5::bigint, null, -2], heading => \'row id\') order by "row id"',
        [(i, i + 13, "long string in a list", "café" if i else None) for i in range(3)])
    run("select a.seq, b.other, b.payload.score from stable_rows(2) a "
        "join stable_rows(3, heading='other', offsets=[]::bigint[]) b on a.seq=b.other order by a.seq",
        [(0, 0, 0), (1, 1, 1)])
    run("select sum(payload.score), count(payload.words[2]) from stable_rows(8195, offsets=[2::bigint])",
        [(sum(range(2, 8197)), sum(i % 3 != 0 for i in range(8195)))])
    run("select seq, payload.words[2] from stable_rows(8195, offsets=[1::bigint]) limit 3 offset 2047",
        [(2047, "café"), (2048, "café"), (2049, None)])
    # Bind the named result column without starting the failing cursor.
    run("select payload.score from stable_rows(-2, offsets=[1::bigint]) limit 0", [])
    for n, stage in enumerate(("bind", "init", "local init", "scan"), 1):
        run(f"select seq from stable_rows(-{n})", error=f"rejected in {stage}")


def checks(binary, bridge, include, folder):
    path = folder / "duck_table_v1.duckdb_extension"
    build("duck_table_v1.c", include, path)
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        package(path, db.execute("pragma platform").fetchone()[0], "v1.5.6")
        db.execute("load '" + str(path).replace("'", "''") + "'")
        reference(db)("select seq from stable_array_rows(1, pair=[3,4]::bigint[2])", [(0,)])
        queries(reference(db))

    run = cli(binary, f"{bridge}={path}", lifecycle=("v1 table", "v1 array"))
    queries(run)
    # A named fixed-size array parameter skips only the table that declares it.
    p = run("select seq from stable_rows(1)", [(0,)])
    skipped = [line for line in p.stderr.splitlines() if "DuckDB partial:" in line]
    if len(skipped) != 1 or "stable_array_rows" not in skipped[0]:
        raise AssertionError(f"expected only stable_array_rows to be skipped\n{p.stderr}")
    # The host rebinds before scanning. Reject a change inside the struct
    # and destroy the newly initialized cursor without calling scan.
    p = run("select payload.score from stable_rows(-5, offsets=[1::bigint])",
            error="extension table schema changed")
    if "0 live, 1 starts" not in p.stderr:
        raise AssertionError(f"expected one cursor and complete cleanup\n{p.stderr}")
    print("ok DuckDB C v1 tables", flush=True)
