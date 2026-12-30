"""Exercise ordered stable-C replacement scans and COPY callbacks."""

import argparse
from pathlib import Path
import tempfile

import duckdb

from check import build, cli, reference
from check_v1 import package
from host_query import script


def queries(run, directory, batch):
    run("select * from either_scan", [(1, "either_scan")])
    run("select t.s, t.i from 'A''B.probe' as t(i, s)", [("A'B.probe", 2)])
    run('select * from "Mixed Case.probe"', [(2, "Mixed Case.probe")])
    run("select a.i as x, b.i as y from either_scan a(i,s) cross join 'other.probe' b(i,s)", [(1, 2)])
    run("with either_scan(n) as (select 7) select * from either_scan", [(7,)])
    batch("create temp table either_scan(n integer); insert into either_scan values (5); "
          "select n as id from either_scan", [(5,)])
    batch("create temp table actual_table(n integer); insert into actual_table values (5); "
          "select a.n as id, b.i as y from actual_table a cross join 'other.probe' b(i,s)", [(5, 2)])
    run("select * from reject_scan", error="replacement rejected")

    def path(name):
        return str(directory / name).replace("'", "''")

    run(f"copy (select i::bigint as n from range(5001) t(i)) to '{path('sums.probe')}' "
        "(format probe, bias 7)", [(5001,)])
    total = sum(range(5001)) + 7
    assert (directory / "sums.probe").read_text() == f"{total}\n"
    batch(f"create temp table loaded(total bigint); copy loaded from '{path('sums.probe')}' "
          "(format probe, bias 3); select total as id from loaded", [(total + 3,)])
    run(f"copy (select i::bigint as n from range(0) t(i)) to '{path('empty.probe')}' (format probe)", [(0,)])
    assert (directory / "empty.probe").read_text() == "0\n"
    run(f"select a.label as x, b.label as y from '{path('sums.probe')}' a cross join '{path('empty.probe')}' b",
        [(str(directory / "sums.probe"), str(directory / "empty.probe"))])
    for stage, message in [("init", "start writer"), ("sink", "write rows"), ("finish", "finish writer")]:
        name = f"fail_{stage}.probe"
        run(f"copy (select 1::bigint as n) to '{path(name)}' (format probe)", error=f"failed to {message}")
        assert not (directory / name).exists()


def checks(binary, bridge, include, folder):
    fixture = folder / "duck_replace_v1.duckdb_extension"
    build("duck_replace_v1.c", include, fixture)
    with duckdb.connect(config={"allow_unsigned_extensions": "true", "threads": 1}) as db:
        package(fixture, db.execute("pragma platform").fetchone()[0], "v1.5.6")
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        with tempfile.TemporaryDirectory(dir=folder) as tmp:
            queries(reference(db), Path(tmp), reference(db))

    exercise(binary, bridge, fixture, folder)


def exercise(binary, bridge, fixture, folder):
    plugin = f"{bridge}={fixture}"
    lifecycle = ("v1 hook 1", "v1 hook 2", "v1 format")
    run = cli(binary, plugin, lifecycle=lifecycle)

    def batch(sql, expected):
        result = script(binary, plugin, [sql], expected)
        for name in lifecycle:
            assert result.stderr.count(f"{name} close: 0 live") == 1, result.stderr

    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        queries(run, Path(tmp), batch)
        # Neither a damaged table accepted by the hook nor a declined file may lose its metadata error.
        broken = Path(tmp) / "broken.probe"
        broken.mkdir()
        (broken / "metadata").touch()
        declined = Path(tmp) / "declined.data"
        declined.touch()
        for target in (broken, declined):
            path = str(target).replace("'", "''")
            run(f"select * from '{path}'", error=f"{target.name}/metadata")
    run('set enable_external_access = false; select * from "Mixed Case.probe"', error="external access is disabled")
    run("select * from unsafe_scan", error="invalid DuckDB replacement function name")
    run("select * from missing_probe_table", error="missing_probe_table")
    print("ok DuckDB C v1 replacement scans and COPY", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("duckdb_include", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        checks(args.iceblood, args.bridge.resolve(), args.duckdb_include, Path(tmp).resolve())
