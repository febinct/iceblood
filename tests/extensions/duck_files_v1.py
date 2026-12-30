"""A stable C v1 reader keeps a file across bind and scan."""

import os

import duckdb

from check import build, cli, reference
from check_v1 import package


def checks(binary, bridge, include, folder):
    fixture = folder / "duck_files_v1.duckdb_extension"
    build("duck_files_v1.c", include, fixture)
    data = folder / "input.data"
    data.write_bytes(b"012345")
    missing = folder / "absent.data"

    def query(path, function="stable_file"):
        args = ", ".join("'" + str(p).replace("'", "''") + "'" for p in (path, missing))
        return f"select payload from {function}({args})"

    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        package(fixture, db.execute("pragma platform").fetchone()[0], "v1.5.6")
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        reference(db)(query(data), [("12345",)])

    run = cli(binary, f"{bridge}={fixture}")
    retained = cli(binary, f"{bridge}={fixture}", lifecycle=("v1 retained",))
    retained(query(data, "retained_file"), [("12345",)])
    run(query(data.as_uri()), [("12345",)])
    run(query("s3://bucket/key"), error="remote filesystem")
    link = folder / "input-link.data"
    link.symlink_to(fixture)
    run(query(link), error="extension packages")
    pipe = folder / "input.pipe"
    os.mkfifo(pipe)
    run(query(pipe), error="regular file")
    print("ok DuckDB C v1 local files", flush=True)
