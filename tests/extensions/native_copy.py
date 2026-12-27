"""Exercise native COPY formats through the CLI and the cancellable pipe session."""

import json
import os
from pathlib import Path
import re
import select
import struct
import subprocess
import tempfile

from check import cli
from host_query import read, script


def lifecycle(result, opened=1, finalized=1, destroyed=1, *, updates=None):
    counts = re.findall(r"copy close: 0 live, (\d+) open, (\d+) update, (\d+) finalize, (\d+) destroy",
                        result.stderr)
    if len(counts) == 1:
        o, u, f, d = map(int, counts[0])
        if (o, f, d) == (opened, finalized, destroyed) and (updates is None or u == updates):
            return u
    raise AssertionError(f"{result.args!r}\nexpected {opened} open, {updates} update, "
                         f"{finalized} finalize, {destroyed} destroy\n{result.stderr}")


def during_read(command, *, request=None, insert=None):
    # Wait for the first update so neither cancellation nor a concurrent
    # commit can race binding or initialization.
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
        try:
            if request:
                p.stdin.write(struct.pack("<Q", len(request)) + request + bytes(8))
                p.stdin.flush()
            start = os.read(p.stderr.fileno(), 4096) if select.select([p.stderr], [], [], 15)[0] else b""
            if b"reading copy rows" not in start:
                raise AssertionError(f"{command!r} did not start a read: {start!r}")
            if insert:
                subprocess.run(insert, check=True, stdout=subprocess.DEVNULL, timeout=15)
            # In pipe mode EOF cancels the request. In CLI mode the fixture
            # consumes one record from stdin after the other writer commits.
            out, err = p.communicate(struct.pack("=qB", 7, 0) if insert else None, timeout=15)
        finally:
            if p.poll() is None:
                p.kill()
    return subprocess.CompletedProcess(command, p.returncode, out, (start + err).decode())


def cancel(binary, library, sql):
    command = [binary, "pipe", "--no-init", "--extension", f"{library}=slow"]
    result = during_read(command, request=json.dumps({"id": 1, "sql": sql}).encode())
    if result.returncode or b'"sqlstate":"57014"' not in result.stdout:
        raise AssertionError(result)
    lifecycle(result, 1, 0, 1)


def conflict(binary, library, root):
    # Key checks depend on the original snapshot. Reopening the source to
    # retry the INSERT would observe EOF and silently import nothing.
    command = [binary, "--no-init", "--folder", root]
    subprocess.run([*command, "create table items(id bigint primary key, label varchar)"],
                   check=True, stdout=subprocess.DEVNULL, timeout=15)
    result = during_read([*command, "--extension", f"{library}=slow",
                          "copy items from '/dev/stdin' (format native_records)"],
                         insert=[*command, "insert into items values (-1, 'other')"])
    if result.returncode != 1 or "another writer changed items" not in result.stderr:
        raise AssertionError(result)
    lifecycle(result, updates=2)
    cli(binary, options=("--folder", root))("select * from items", [(-1, "other")])


def checks(binary, path):
    with tempfile.TemporaryDirectory() as tmp:
        run_checks(binary, Path(path), Path(tmp))


def run_checks(binary, path, root):
    def configured(mode):
        return cli(binary, f"{path}={mode}", lifecycle=("copy",))

    def target(name):
        return "'" + str(root / name).replace("'", "''") + "'"

    run = configured("")
    for mode, error in [("flags", "invalid COPY descriptor"), ("missing", "missing finalize callback")]:
        lifecycle(configured(mode)("select 1", error=error), 0, 0, 0, updates=0)
    lifecycle(run("select native_records()", error="no function native_records"), 0, 0, 0, updates=0)

    # The extension still receives its own bytes in both directions. Bare
    # FORMAT parquet keeps the built-in writer and never enters the callback.
    configured("builtin")("select 1", error="COPY format parquet conflicts with a built-in")
    qualified = configured("qualified")
    fixture = target("owned.bin")
    bare = target("builtin.parquet")
    row = "select 7::bigint as id, 'abc' as label"
    lifecycle(qualified(f"copy ({row}) to {bare} (format parquet)", [(1,)]), 0, 0, 0)
    assert (root / "builtin.parquet").read_bytes()[:4] == b"PAR1"
    lifecycle(qualified(f"copy ({row}) to {fixture} (format 'codec.parquet')", [(1,)]))
    assert (root / "owned.bin").read_bytes() == struct.pack("=qB", 7, 3) + b"abc"
    lifecycle(script(binary, f"{path}=qualified", [
        "create temp table owned(id bigint, label varchar)",
        f"copy owned from {fixture} (format 'codec.parquet')", "select * from owned",
    ], [(7, "abc")]))

    n = 8193
    source = ("select i as id, case i % 4 when 0 then null when 1 then '' when 2 then 'café' "
              f"else 'a' || chr(0) || 'b' end as label from range({n}) t(i) order by i")
    fmt = "format NaTiVe_ReCoRdS"
    options = "(format 'NaTiVe_ReCoRdS', TaG 'café', flag, SKIP '8', buffer_size 4294967296, bias 7, active false)"
    export = f"copy ({source}) to"
    setup = "create temp table items(id bigint, label varchar)"
    records = target("rows 'n labels.bin")
    load = f"copy items from {records}"
    mode = f"{path}=options"
    written = configured("options")(f"{export} {records} {options}", [(n,)])
    # Check bytes independently of the extension's reader.
    labels = (None, b"", "café".encode(), b"a\x00b")
    expected = bytearray()
    for i in range(n):
        label = labels[i % 4]
        expected.extend(struct.pack("=qB", i, 255 if label is None else len(label)))
        expected.extend(label or b"")
    if lifecycle(written) < 2 or (root / "rows 'n labels.bin").read_bytes() != expected:
        raise AssertionError(f"wrong COPY output or no batch split\n{written.stderr}")

    rewrite = configured("rewrite")
    args = "(format rewrite_records, label 'café', delta -4, active false, flag)"
    rebound = rewrite(f"{export} {target('rebound')} {args}", [(n,)])
    if lifecycle(rebound) < 2 or (root / "rebound").read_bytes() != expected:
        raise AssertionError(f"wrong rebound COPY output or no batch split\n{rebound.stderr}")
    ordered = ("select (i % 2051)::bigint as id, case when i < 2051 then 'a' else 'b' end as label "
               "from range(4102) t(i) order by i desc limit 4101")
    order_options = options.replace("'NaTiVe_ReCoRdS'", "rewrite_records")
    sorted_rows = rewrite(f"copy ({ordered}) to {target('ordered')} {order_options}", [(4101,)])
    wanted = b"".join(struct.pack("=qBc", i, 1, label) for i in range(2051)
                      for label in (b"a", b"b") if i or label == b"b")
    if lifecycle(sorted_rows) < 2 or (root / "ordered").read_bytes() != wanted:
        raise AssertionError(f"rewritten COPY lost the original LIMIT or global key order\n{sorted_rows.stderr}")

    simple = "copy (select 7 as i, 'café' as label) to"
    text = f"{simple} {target('text')} (format rewrite_records, text_file)"
    lifecycle(rewrite(text, [(1,)]), 0, 0, 0, updates=0)
    if (root / "text").read_bytes() != "7|café\n".encode():
        raise AssertionError("rewritten CSV changed the query, destination or options")

    for flag, error in [("cycle", "recursive extension COPY TO rewrite"),
                        ("duplicate", "invalid extension COPY TO rewrite"),
                        ("several", "must keep one destination"),
                        ("shape", "must keep one destination"),
                        ("reject", "rejected copy rewrite")]:
        stmt = f"{simple} {target('rejected')} (format rewrite_records, {flag})"
        lifecycle(rewrite(stmt, error=error), 0, 0, 0, updates=0)
        if (root / "rejected").exists():
            raise AssertionError(f"rejected COPY rewrite published output: {flag}")
    # Even a rewrite to a built-in writer must obey the native COPY gate.
    lifecycle(rewrite(f"begin transaction read only; {text}", error="read-only"), 0, 0, 0, updates=0)

    # Request the fields in file order against a differently ordered table.
    columns = "create temp table items(label varchar, extra bigint, id bigint)"
    inspect = ("select count(*) as id, sum(id), count(extra), count(label), "
               "count(*) filter (where label is distinct from case id % 4 when 0 then null "
               "when 1 then '' when 2 then 'café' else 'a' || chr(0) || 'b' end) from items")
    loaded = script(binary, mode, [
        columns, "begin", f"copy items(id, label) from {records} {options}", inspect,
        "rollback", "select count(*) as id from items",
    ], [(n, sum(range(n)), 0, n - (n + 3) // 4, 0), (0,)])
    if lifecycle(loaded) < 2:
        raise AssertionError(loaded.stderr)

    empty = target("empty")
    lifecycle(script(binary, path, [
        setup, f"copy items to {empty} ({fmt})", f"copy items from {empty} ({fmt})",
        "select count(*) as id from items",
    ], [(0,)]), 2, 2, 2, updates=1)

    # A later batch or finalize error must leave preceding rows intact and
    # publish none of the import. The writer removes partial files in destroy.
    out = f"{export} {target('partial')}"
    errors = [("open", "copy open rejected", 0, 0, 0),
              ("update", "second copy update rejected", 0, 1, 2),
              ("finish", "copy finalize rejected", 1, 1, None)]
    for config, message, final, destroy, updates in errors:
        lifecycle(configured(config)(f"{out} ({fmt})", error=message), 1, final, destroy, updates=updates)
        if (root / "partial").exists():
            raise AssertionError(f"file left after failed COPY TO: {config}")
    for config, message, final, destroy, updates in errors + [
        ("excess", "more rows than capacity", 0, 1, 1),
        ("invalid", "invalid extension result validity", 0, 1, 1),
    ]:
        failed = script(binary, f"{path}={config}", [
            setup, "insert into items values (-1, 'keep')", f"{load} ({fmt})",
            "select id, label from items",
        ], [(-1, "keep")], error=message)
        lifecycle(failed, 1, final, destroy, updates=updates)

    host = path.with_name("host_query" + path.suffix)
    nested = cli(binary, host, path, lifecycle=("host_query", "copy"))
    for stmt in (load, out):
        lifecycle(run(f"{setup}; begin transaction read only; {stmt} ({fmt})", error="read-only"),
                  0, 0, 0, updates=0)
        lifecycle(run(f"{setup}; {stmt} ({fmt}, tag ('a', 'b'))", error="tag needs a scalar value"),
                  0, 0, 0, updates=0)
        lifecycle(nested(f"{setup}; " + read(f"{stmt} ({fmt})"), error="cannot run in nested SQL"),
                  0, 0, 0, updates=0)

    cancel(binary, path, f"{setup}; {load} ({fmt})")
    conflict(binary, path, root)
