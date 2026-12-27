"""Stable C v1 scalar bindings, local state and cleanup after partial initialization."""

import duckdb

from check import build, cli, reference
from check_v1 import package


def queries(run):
    many = ", ".join(str(i) for i in range(40))
    run(f"select stable_arity('x') as a, stable_arity(1, 'x', [1,2]) as b, stable_arity({many}) as c", [(1, 3, 40)])
    run("select stable_json('[1,2]'::json)::varchar", [("[1,2]",)])
    run("select 4::bigint::stable_offset as a, try_cast(4::bigint as stable_offset) as b, "
        "try_cast((-1)::bigint as stable_offset) is null as rejected", [(5, 6, True)])
    run("select (-1)::bigint::stable_offset", error="negative offset")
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
