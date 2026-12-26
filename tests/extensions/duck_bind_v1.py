"""Stable C v1 scalar bindings, local state and cleanup after partial initialization."""

import duckdb

from check import build, cli, reference
from check_v1 import package


def queries(run):
    run("select stable_bound(i, 10::bigint) as plus_ten, stable_bound(i, -2::bigint) as minus_two from range(3) t(i) order by i",
        [(10, -2), (11, -1), (12, 0)])
    run("select stable_bound(null::bigint, null::bigint)", [(42,)])
    run("select stable_bound(i, i) from range(1) t(i)", error="offset must be constant")
    for offset, stage in enumerate(("bind", "init", "execution"), 123):
        run(f"select stable_bound(i, {offset}::bigint) from range(1) t(i)", error=f"offset rejected in {stage}")
    return run("select sum(stable_bound(i, 3::bigint)) from range(4096) t(i)", [(sum(range(3, 4099)),)])


def checks(binary, bridge, include, folder):
    path = folder / "duck_bind_v1.duckdb_extension"
    build("duck_bind_v1.c", include, path)
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        package(path, db.execute("pragma platform").fetchone()[0], "v1.5.6")
        db.execute("load '" + str(path).replace("'", "''") + "'")
        queries(reference(db))

    result = queries(cli(binary, f"{bridge}={path}", lifecycle=("v1 bind",), workers=1))
    # One native invocation split into two 2,048-row DuckDB chunks.
    if "0 live, 1 copies, 1 starts, 2 calls" not in result.stderr:
        raise AssertionError(f"expected one scalar binding and local state across chunks\n{result.stderr}")
    print("ok DuckDB C v1 scalar binding", flush=True)
