"""Cross-check local file I/O, positional reads and writes, and handle lifetimes."""

import os

from check import build, cli, package, reference


def query(path):
    return "select duck_files('" + str(path).replace("'", "''") + "')"


def round_trip(run, path):
    path.write_bytes(b"replace me completely")
    run(query(path), [("abcdef",)])
    assert path.read_bytes() == b"abcdef"


def checks(binary, bridge, include, folder):
    import duckdb

    fixture = folder / "duck_files.duckdb_extension"
    build("duck_files.c", include, fixture)
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        package(fixture, db.execute("pragma platform").fetchone()[0], "v" + duckdb.__version__)
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        round_trip(reference(db), folder / "reference.data")

    run = cli(binary, f"{bridge}={fixture}")
    round_trip(run, folder / "iceblood.data")
    run(query("s3://example/no-access"), error="remote filesystem")
    pipe = folder / "pipe"
    os.mkfifo(pipe)
    # Hold the reader to ensure a nonblocking writer can open the FIFO.
    fd = os.open(pipe, os.O_NONBLOCK | os.O_RDONLY)
    try:
        run(query(pipe), error="regular file")
    finally:
        os.close(fd)
    target = folder / "protected.DUCKDB_EXTENSION"
    target.write_bytes(b"preserve this")
    alias = folder / "alias.data"
    alias.symlink_to(target)
    run(query(alias), error="extension packages")
    assert target.read_bytes() == b"preserve this"
