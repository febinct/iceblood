"""Compare the C v2 COPY lifecycle, stored bytes and SQL results in both hosts."""

import os
from pathlib import Path
import struct
import sys
import tempfile
from unittest.mock import patch

from check import build, cli, package, reference
from host_query import script


def queries(run, folder, host=None):
    duck = host is None
    path = folder / ("reference.checkcopy" if duck else "adapter.checkcopy")
    target = str(path).replace("'", "''")
    options = "(format checkcopy, marker 'yes', bias 7, bare)"
    copy = (f"copy (select nullif(i, 2301) as i from range(5001) t(i) order by t.i) "
            f"to '{target}' {options}")
    result = run(copy, [(5001,)])
    if not duck and "3 batches, 1 finishes" not in result.stderr:
        raise AssertionError(result.stderr)
    expected = [i if i != 2301 else -(2**63) for i in range(5001)]
    if path.read_bytes() != struct.pack("=5001q", *expected):
        raise AssertionError("COPY TO changed row order, values or NULLs")
    statements = ["create or replace temp table copied(i bigint)",
                  f"copy copied from '{target}' (format checkcopy)",
                  "select count(*) as id, count(i) as m, sum(i) as total from copied"]

    def read(expected, error=None):
        if duck:
            run("; ".join(statements), expected, error=error)
        else:
            result = script(*host, statements, expected, error=error)
            if result.stderr.count("checkcopy close: 0 live") != 1:
                raise AssertionError(result.stderr)

    read([(5001, 5000, sum(range(5001)) - 2301)])
    path.unlink()
    result = run(f"copy (select i from range(0) t(i)) to '{target}' {options}", [(0,)])
    if not duck and "0 batches, 1 finishes" not in result.stderr:
        raise AssertionError(result.stderr)
    read([(0, 0, None)])
    path.unlink()
    run(copy.replace("'yes'", "'no'"), error="rejected marker")
    result = run(f"copy (select -42::bigint as i) to '{target}' {options}", error="rejected at flush")
    if not duck and "1 batches, 0 finishes" not in result.stderr:
        raise AssertionError(result.stderr)
    path.write_bytes(struct.pack("=q", -43))
    read([(0, 0, None)], error="rejected at read")


def checks(binary, bridge, include, folder):
    import duckdb

    fixture = folder / "duck_copy.duckdb_extension"
    build("duck_copy.c", include, fixture)
    with duckdb.connect(config={"allow_unsigned_extensions": "true", "threads": "1"}) as db:
        package(fixture, db.execute("pragma platform").fetchone()[0], "v" + duckdb.__version__)
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        queries(reference(db), folder)
    adapter(binary, bridge, fixture, folder)


def adapter(binary, bridge, fixture, folder):
    plugin = f"{bridge}={fixture}"
    run = cli(binary, plugin, lifecycle=("checkcopy",))
    queries(run, folder, (binary, plugin))
    with patch.dict(os.environ, ICEBLOOD_TEST_NO_FLUSH="1"):
        run("select 1", error="COPY TO requires batch and flush callbacks")
    print("ok C v2 COPY", flush=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        checks(*sys.argv[1:], Path(tmp))
