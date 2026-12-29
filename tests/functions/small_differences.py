#!/usr/bin/env python3
"""small_differences.py BINARY SEED: compares four DuckDB 2.0.1 compatibility behaviors
against iceblood over random cases (zones, dates 1900-2100, formats, steps, geometries)
in under a minute:
  1. COPY to CSV and JSON writes TIMESTAMPTZ in the session's zone (scalar, nested,
     TIMESTAMPFORMAT, PARTITION_BY, PER_THREAD_OUTPUT, EXPORT/IMPORT DATABASE,
     TIMESTAMPTZ_NS, TIMETZ, infinity/NULL, DST gap/overlap, iceblood serve).
  2. Step 0 in FROM range()/generate_series() fails (integers, intervals, lateral,
     PREPARE/EXECUTE), while scalar list, unnest(), FROM unnest(), and NULLs succeed.
  3. strptime/try_strptime with both %Z and %n (positions, list forms, mixed %n/%Z,
     unknown zones, DST transitions).
  4. hash() of GEOMETRY (all shapes, EMPTY, Z/M/ZM, CRS, NULL, lists, structs, maps).
"""

import csv
import io
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor

import duckdb

BIN = os.path.abspath(sys.argv[1])
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 1

ZONES = [
    "UTC",
    "Asia/Kolkata",
    "America/New_York",
    "Europe/Berlin",
    "Australia/Lord_Howe",
    "America/St_Johns",
    "Pacific/Auckland",
    "Asia/Kathmandu",
    "Asia/Tokyo",
    "Etc/GMT+8",
    "America/Sao_Paulo",
]

SPECIAL_MOMENTS = [
    "1900-01-01 12:00:00+00",
    "1905-06-15 06:30:00+00",
    "1970-01-01 00:00:00+00",
    "2024-03-10 06:59:59+00",
    "2024-03-10 07:00:00+00",
    "2024-11-03 05:30:00+00",
    "2024-11-03 06:30:00+00",
    "2024-03-31 00:59:59+00",
    "2024-03-31 01:00:00+00",
    "2024-10-27 00:30:00+00",
    "2024-10-27 01:30:00+00",
    "2024-04-06 15:15:00+00",
    "2024-10-05 15:45:00+00",
    "2099-12-31 23:59:59+00",
]

TF_FORMATS = [
    None,
    "%Y-%m-%d %H:%M:%S",
    "%Y-%m-%d %H:%M:%S %z",
    "%Y-%m-%d %H:%M:%S %Z",
    "%Y-%m-%d %H:%M:%S %z %Z",
    "%Y/%m/%dT%H:%M:%S.%f %z",
    "%c",
]


def rand_moment(rng, allow_far=True):
    r = rng.random()
    if allow_far and r < 0.08:
        return rng.choice(["infinity", "-infinity"])
    if r < 0.35:
        return rng.choice(SPECIAL_MOMENTS)
    y = rng.randint(1900, 2100)
    m = rng.randint(1, 12)
    d = rng.randint(1, 28)
    hh = rng.randint(0, 23)
    mm = rng.randint(0, 59)
    ss = rng.randint(0, 59)
    return f"{y:04d}-{m:02d}-{d:02d} {hh:02d}:{mm:02d}:{ss:02d}+00"


def rand_ns_moment(rng):
    base = rand_moment(rng, allow_far=True)
    if "inf" in base:
        return base
    frac = rng.choice(["", ".5", ".000000005", ".123456789", ".987654321"])
    return base[:-3] + frac + "+00"


def rand_timetz(rng):
    hh = rng.randint(0, 23)
    mm = rng.randint(0, 59)
    ss = rng.randint(0, 59)
    off = rng.choice(["+00", "+02", "-05", "+05:30", "-03:30"])
    return f"{hh:02d}:{mm:02d}:{ss:02d}{off}"


def run_iceblood(sql, folder=None):
    cmd = [BIN, "--no-init"]
    if folder is not None:
        cmd += ["--folder", folder]
    cmd.append(sql)
    return subprocess.run(cmd, capture_output=True, text=True, timeout=60)


def read_tree(root):
    out = {}
    for p, _, fs in os.walk(root):
        for fn in fs:
            rel = os.path.relpath(os.path.join(p, fn), root)
            out[rel] = open(os.path.join(p, fn), "rb").read()
    return out


def check_copy_zones(rng, work):
    """60 random COPY CSV/JSON/partitioned/per_thread_output/EXPORT+IMPORT cases."""
    cases = []
    for i in range(50):
        tz = rng.choice(ZONES)
        fmt = rng.choice(["csv", "json"])
        tf = rng.choice(TF_FORMATS)
        m1, m2 = rand_moment(rng), rand_moment(rng)
        ns1 = rand_ns_moment(rng)
        ttz = rand_timetz(rng)
        null_row = rng.random() < 0.2
        vals = (
            "NULL::TIMESTAMPTZ, NULL::TIMESTAMPTZ_NS, NULL::TIMESTAMPTZ[], "
            "NULL::STRUCT(a TIMESTAMPTZ), NULL::MAP(VARCHAR, TIMESTAMPTZ), NULL::TIMETZ"
            if null_row
            else (
                f"'{m1}'::TIMESTAMPTZ, '{ns1}'::TIMESTAMPTZ_NS, "
                f"['{m1}'::TIMESTAMPTZ, '{m2}'::TIMESTAMPTZ, NULL], "
                f"{{'a': '{m1}'::TIMESTAMPTZ}}, "
                f"MAP {{'k': '{m2}'::TIMESTAMPTZ}}, "
                f"'{ttz}'::TIMETZ"
            )
        )
        sel = (
            f"SELECT t1, t2, t3, t4, t5, t6 FROM (VALUES ({vals})) v(t1, t2, t3, t4, t5, t6)"
        )
        opts = [f"FORMAT {fmt}"]
        if fmt == "csv":
            opts.append("HEADER false")
        elif rng.random() < 0.25:
            opts.append("ARRAY true")
        if tf is not None:
            opts.append(f"TIMESTAMPFORMAT '{tf}'")
        mode = rng.choice(["single", "single", "single", "partition", "pto"])
        if mode == "partition":
            sel = f"SELECT 1 AS p, t1, t2, t3, t4, t5, t6 FROM (VALUES ({vals})) v(t1, t2, t3, t4, t5, t6)"
            opts.append("PARTITION_BY (p)")
        elif mode == "pto":
            opts.append("PER_THREAD_OUTPUT true")
        cases.append((i, tz, fmt, mode, sel, ", ".join(opts)))

    failures = []
    # Run DuckDB in-process and iceblood in parallel batches.
    duck_out = {}
    con = duckdb.connect()
    for i, tz, fmt, mode, sel, opt_str in cases:
        dd = os.path.join(work, f"d_copy_{i}")
        os.makedirs(dd, exist_ok=True)
        target = os.path.join(dd, f"out.{fmt}" if mode == "single" else "out")
        con.execute(f"SET timezone = '{tz}'")
        con.execute(f"COPY ({sel}) TO '{target}' ({opt_str})")
        duck_out[i] = read_tree(dd)

    def run_one(case):
        i, tz, fmt, mode, sel, opt_str = case
        od = os.path.join(work, f"o_copy_{i}")
        os.makedirs(od, exist_ok=True)
        target = os.path.join(od, f"out.{fmt}" if mode == "single" else "out")
        sql = f"SET timezone = '{tz}'; COPY ({sel}) TO '{target}' ({opt_str})"
        r = run_iceblood(sql)
        if r.returncode != 0:
            return (i, f"iceblood failed ({tz}): {r.stderr[:250]}")
        got = read_tree(od)
        want = duck_out[i]
        if mode == "pto":
            if sorted(got.values()) != sorted(want.values()):
                return (i, f"PTO mismatch ({tz}, {opt_str}): got={got} want={want}")
        elif got != want:
            return (i, f"COPY mismatch ({tz}, {opt_str}):\n  got ={got}\n  want={want}")
        return None

    with ThreadPoolExecutor(4) as ex:
        for err in ex.map(run_one, cases):
            if err:
                failures.append(err[1])

    # EXPORT DATABASE / IMPORT DATABASE across different time zones (10 random cases).
    for i in range(10):
        tz_exp = rng.choice(ZONES)
        tz_imp = rng.choice(ZONES)
        fmt = rng.choice(["csv", "json"])
        m1, m2 = rand_moment(rng), rand_moment(rng)
        exp_o = os.path.join(work, f"exp_o_{i}")
        exp_d = os.path.join(work, f"exp_d_{i}")
        db_src = os.path.join(work, f"db_src_{i}")
        db_dst = os.path.join(work, f"db_dst_{i}")
        os.makedirs(db_src)
        os.makedirs(db_dst)
        setup = (
            "CREATE TABLE t (id INT, ts TIMESTAMPTZ, l TIMESTAMPTZ[]); "
            f"INSERT INTO t VALUES (1, '{m1}', ['{m1}', '{m2}', NULL]), (2, NULL, []);"
        )
        r = run_iceblood(
            f"{setup} SET timezone = '{tz_exp}'; EXPORT DATABASE '{exp_o}' (FORMAT {fmt});",
            folder=db_src,
        )
        if r.returncode != 0:
            failures.append(f"EXPORT {i} failed: {r.stderr[:250]}")
            continue
        r2 = run_iceblood(
            f"SET timezone = '{tz_imp}'; IMPORT DATABASE '{exp_o}'; "
            "SET timezone = 'UTC'; SELECT id, ts::VARCHAR, l::VARCHAR FROM t ORDER BY id;",
            folder=db_dst,
        )
        if r2.returncode != 0:
            failures.append(f"IMPORT {i} failed: {r2.stderr[:250]}")
            continue
        c1 = duckdb.connect()
        c1.execute(setup)
        c1.execute(f"SET timezone = '{tz_exp}'")
        c1.execute(f"EXPORT DATABASE '{exp_d}' (FORMAT {fmt})")
        c2 = duckdb.connect()
        c2.execute(f"SET timezone = '{tz_imp}'")
        c2.execute(f"IMPORT DATABASE '{exp_d}'")
        c2.execute("SET timezone = 'UTC'")
        want_rows = c2.execute("SELECT id, ts::VARCHAR, l::VARCHAR FROM t ORDER BY id").fetchall()
        # Parse only the final SELECT output (skipping earlier statement headers/counts).
        all_lines = [ln for ln in r2.stdout.strip().splitlines() if ln]
        hdr_idx = max(j for j, ln in enumerate(all_lines) if ln.startswith("id,"))
        got_rows = list(csv.reader(io.StringIO("\n".join(all_lines[hdr_idx + 1:]))))
        want_str = [[str(v) if v is not None else "NULL" for v in row] for row in want_rows]
        if got_rows != want_str:
            failures.append(f"EXPORT/IMPORT {i} rows differ: got={got_rows} want={want_str}")
            continue
        # Compare exported data file bytes directly with DuckDB too.
        ext = "csv" if fmt == "csv" else "json"
        if open(f"{exp_o}/t.{ext}", "rb").read() != open(f"{exp_d}/t.{ext}", "rb").read():
            failures.append(
                f"EXPORT file bytes differ ({tz_exp}, {fmt}):\n"
                f"  ours={open(f'{exp_o}/t.{ext}', 'rb').read()}\n"
                f"  duck={open(f'{exp_d}/t.{ext}', 'rb').read()}"
            )

    # iceblood serve: test both --init timezone over HTTP COPY and per-client session timezone over PG wire.
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]
    sock.close()
    psock = socket.socket()
    psock.bind(("127.0.0.1", 0))
    pg_port = psock.getsockname()[1]
    psock.close()
    srv_dir = os.path.join(work, "srv")
    os.makedirs(srv_dir)
    init_sql = os.path.join(srv_dir, "init.sql")
    open(init_sql, "w").write("SET timezone = 'Asia/Kolkata';\n")
    proc = subprocess.Popen(
        [
            BIN, "serve", "--init", init_sql, "--listen", f"127.0.0.1:{port}",
            "--pg-listen", f"127.0.0.1:{pg_port}", "--folder", srv_dir, "--allow-paths", "--allow-writes",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        ready = False
        for _ in range(50):
            if proc.poll() is not None:
                break
            try:
                urllib.request.urlopen(f"http://127.0.0.1:{port}/v1/server", timeout=1).read()
                ready = True
                break
            except Exception:
                time.sleep(0.05)
        if not ready:
            failures.append(f"iceblood serve failed to start: {proc.stderr.read().decode()[:300]}")
        else:
            out_csv = os.path.join(srv_dir, "s.csv")
            out_json = os.path.join(srv_dir, "s.json")
            for sql in [
                f"COPY (SELECT '1900-01-01 12:00:00+00'::TIMESTAMPTZ AS ts) TO '{out_csv}' (HEADER false)",
                f"COPY (SELECT '1900-01-01 12:00:00+00'::TIMESTAMPTZ AS ts) TO '{out_json}'",
            ]:
                req = urllib.request.Request(
                    f"http://127.0.0.1:{port}/v1/query",
                    data=sql.encode(),
                    headers={"Content-Type": "text/plain"},
                )
                urllib.request.urlopen(req, timeout=10).read()
            if open(out_csv).read() != "1900-01-01 17:21:10+05:21:10\n":
                failures.append(f"serve CSV wrong: {open(out_csv).read()!r}")
            if open(out_json).read() != '{"ts":"1900-01-01 17:21:10+05:21:10"}\n':
                failures.append(f"serve JSON wrong: {open(out_json).read()!r}")

            # PG wire client sets its own session timezone and runs COPY TO STDOUT (FORMAT CSV).
            def pg_copy_in_zone(tz_name):
                c = socket.create_connection(("127.0.0.1", pg_port), timeout=5)
                try:
                    body = b"\x00\x03\x00\x00user\x00test\x00database\x00main\x00TimeZone\x00" + tz_name.encode() + b"\x00\x00"
                    c.sendall((len(body) + 4).to_bytes(4, "big") + body)
                    buf = bytearray()
                    def read_until_ready():
                        copy_bytes = bytearray()
                        while True:
                            while len(buf) < 5:
                                chunk = c.recv(4096)
                                if not chunk:
                                    raise RuntimeError("EOF from pg wire")
                                buf.extend(chunk)
                            tag = chr(buf[0])
                            mlen = int.from_bytes(buf[1:5], "big")
                            while len(buf) < 1 + mlen:
                                chunk = c.recv(4096)
                                if not chunk:
                                    raise RuntimeError("EOF from pg wire body")
                                buf.extend(chunk)
                            payload = bytes(buf[5 : 1 + mlen])
                            del buf[: 1 + mlen]
                            if tag == "d":
                                copy_bytes.extend(payload)
                            elif tag == "E":
                                raise RuntimeError(f"PG error: {payload!r}")
                            elif tag == "Z":
                                return copy_bytes.decode()
                    read_until_ready()
                    q = b"COPY (SELECT '1900-01-01 12:00:00+00'::TIMESTAMPTZ, ['1900-01-01 12:00:00+00'::TIMESTAMPTZ]) TO STDOUT (FORMAT CSV)\x00"
                    c.sendall(b"Q" + (len(q) + 4).to_bytes(4, "big") + q)
                    return read_until_ready()
                finally:
                    c.close()

            pg_ny = pg_copy_in_zone("America/New_York")
            pg_kol = pg_copy_in_zone("Asia/Kolkata")
            if pg_ny.count("1900-01-01 07:00:00-05") != 2:
                failures.append(f"serve PG NY COPY wrong: {pg_ny!r}")
            if pg_kol.count("1900-01-01 17:21:10+05:21:10") != 2:
                failures.append(f"serve PG Kolkata COPY wrong: {pg_kol!r}")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()

    return 62, failures


def check_step_zero(rng):
    """60 random range/generate_series cases across FROM, unnest, lateral, EXECUTE."""
    queries = []
    for _ in range(60):
        fn = rng.choice(["range", "generate_series"])
        kind = rng.choice(["int_from", "ts_from", "lateral_int", "lateral_ts", "list", "unnest_from", "exec"])
        if kind == "int_from":
            a = rng.choice(["NULL::INT", str(rng.randint(-10, 10))])
            b = rng.choice(["NULL::INT", str(rng.randint(-10, 10))])
            s = rng.choice(["0", "0", "NULL::INT", "1", "-2", "3"])
            queries.append((f"SELECT * FROM {fn}({a}, {b}, {s}) ORDER BY 1", None))
        elif kind == "ts_from":
            a = rng.choice(["NULL::TIMESTAMP", "TIMESTAMP '2020-01-01 00:00:00'", "TIMESTAMPTZ '2020-01-01 00:00:00+00'"])
            b = rng.choice(["NULL::TIMESTAMP", "TIMESTAMP '2020-01-04 00:00:00'", "TIMESTAMPTZ '2020-01-04 00:00:00+00'"])
            if "TIMESTAMPTZ" in a and "TIMESTAMP '" in b:
                b = "TIMESTAMPTZ '2020-01-04 00:00:00+00'"
            if "TIMESTAMPTZ" in b and "TIMESTAMP '" in a:
                a = "TIMESTAMPTZ '2020-01-01 00:00:00+00'"
            s = rng.choice(["INTERVAL 0 DAY", "INTERVAL 0 SECOND", "NULL::INTERVAL", "INTERVAL 1 DAY", "INTERVAL '-1 DAY'"])
            queries.append((f"SELECT * FROM {fn}({a}, {b}, {s}) ORDER BY 1", None))
        elif kind == "lateral_int":
            svals = rng.choice(["(0), (2)", "(2), (0)", "(NULL::INT), (2)", "(1), (3)"])
            a = rng.choice(["1", "NULL::INT"])
            queries.append((f"SELECT s, r FROM (VALUES {svals}) t(s), {fn}({a}, 6, s) u(r) ORDER BY 1, 2", None))
        elif kind == "lateral_ts":
            svals = rng.choice(["(INTERVAL 0 DAY)", "(INTERVAL 1 DAY), (INTERVAL 0 SECOND)", "(NULL::INTERVAL), (INTERVAL 2 DAY)"])
            queries.append((f"SELECT r FROM (VALUES {svals}) t(s), {fn}(TIMESTAMP '2020-01-01', TIMESTAMP '2020-01-04', s) u(r) ORDER BY 1", None))
        elif kind == "list":
            s = rng.choice(["0", "1", "-1", "NULL::INT"])
            queries.append((f"SELECT {fn}(1, 5, {s})::VARCHAR", None))
        elif kind == "unnest_from":
            s = rng.choice(["0", "2", "NULL::INT"])
            queries.append((f"SELECT * FROM unnest({fn}(1, 5, {s})) ORDER BY 1", None))
        else:
            p = rng.choice(["0", "NULL::INT", "2"])
            queries.append((f"PREPARE p AS SELECT * FROM {fn}(1, 6, $1) ORDER BY 1; EXECUTE p({p});", (fn, p)))

    con = duckdb.connect()
    want_list = []
    for sql, prep in queries:
        if prep is None:
            try:
                want_list.append((False, [tuple(str(v) if v is not None else "NULL" for v in r) for r in con.execute(sql).fetchall()]))
            except duckdb.Error:
                want_list.append((True, None))
        else:
            fn, p = prep
            pval = None if "NULL" in p else int(p)
            try:
                want_list.append((False, [tuple(str(v) if v is not None else "NULL" for v in r) for r in con.execute(f"SELECT * FROM {fn}(1, 6, $1) ORDER BY 1", [pval]).fetchall()]))
            except duckdb.Error:
                want_list.append((True, None))

    failures = []

    def run_one(idx):
        sql, _ = queries[idx]
        want_err, want = want_list[idx]
        r = run_iceblood(sql)
        got_err = r.returncode != 0
        if want_err != got_err:
            return f"step0 {idx} error mismatch: sql={sql!r} duck_err={want_err} ours_err={got_err} stderr={r.stderr[:200]}"
        if not want_err:
            lines = r.stdout.strip().splitlines()[1:]
            if len(lines) != len(want):
                return f"step0 {idx} rows mismatch: sql={sql!r} got={lines} want={want}"
        return None

    with ThreadPoolExecutor(4) as ex:
        for err in ex.map(run_one, range(len(queries))):
            if err:
                failures.append(err)
    return len(queries), failures


def check_strptime(rng):
    """60 random strptime/try_strptime cases with %Z and %n."""
    zlist = [z for z in ZONES if z != "UTC"] + ["UTC", "EST", "CST"]
    bad_zones = ["NoSuch/Zone", "Mars/Olympus", "FooBar"]
    queries = []
    for _ in range(60):
        session_tz = rng.choice(["UTC", "UTC", "America/New_York", "Asia/Kolkata"])
        fn = rng.choice(["strptime", "try_strptime"])
        z = rng.choice(bad_zones if fn == "try_strptime" and rng.random() < 0.35 else zlist)
        y = rng.randint(1900, 2100)
        m = rng.randint(1, 12)
        d = rng.randint(1, 28)
        hh = rng.randint(0, 23)
        mm = rng.randint(0, 59)
        ss = rng.randint(0, 59)
        ns = rng.choice(["5", "05", "000000005", "123456789", "900000001"])
        # Occasionally hit DST gap/overlap in America/New_York
        if z == "America/New_York" and rng.random() < 0.4:
            date_s, time_s = rng.choice([("2024-03-10", "02:30:00"), ("2024-11-03", "01:30:00")])
        else:
            date_s, time_s = f"{y:04d}-{m:02d}-{d:02d}", f"{hh:02d}:{mm:02d}:{ss:02d}"
        pos = rng.choice(["first", "mid", "last", "list_mix_n", "list_mix_z", "special"])
        if pos == "first":
            s, fmt = f"{z} {date_s} {time_s} {ns}", "'%Z %Y-%m-%d %H:%M:%S %n'"
        elif pos == "mid":
            s, fmt = f"{date_s} {time_s} {z} {ns}", "'%Y-%m-%d %H:%M:%S %Z %n'"
        elif pos == "last":
            s, fmt = f"{date_s} {time_s}.{ns} {z}", "'%Y-%m-%d %H:%M:%S.%n %Z'"
        elif pos == "list_mix_n":
            with_n = rng.random() < 0.5
            s = f"{date_s} {z} {ns}" if with_n else f"{date_s} {z}"
            fmt = "['%Y-%m-%d %Z %n', '%Y-%m-%d %Z']" if rng.random() < 0.5 else "['%Y-%m-%d %Z', '%Y-%m-%d %Z %n']"
        elif pos == "list_mix_z":
            if rng.random() < 0.5:
                s = f"{date_s} {ns}"
                fmt = "['%Y-%m-%d %n', '%Y-%m-%d %Z']"
            else:
                s = f"{date_s} {z}"
                fmt = "['%Y-%m-%d %n', '%Y-%m-%d %Z']"
        else:
            s = rng.choice(["infinity", "-infinity", "epoch"])
            fmt = "'%Y-%m-%d %Z %n'"
        q = f"SET timezone = '{session_tz}'; SELECT typeof({fn}('{s}', {fmt})), coalesce({fn}('{s}', {fmt})::VARCHAR, '<null>')"
        queries.append((session_tz, q, f"SELECT typeof({fn}('{s}', {fmt})), coalesce({fn}('{s}', {fmt})::VARCHAR, '<null>')"))

    con = duckdb.connect()
    failures = []
    want_list = []
    for session_tz, _, sel in queries:
        con.execute(f"SET timezone = '{session_tz}'")
        try:
            want_list.append((False, con.execute(sel).fetchall()))
        except duckdb.Error:
            want_list.append((True, None))

    def check_one(idx):
        _, full_sql, _ = queries[idx]
        want_err, want = want_list[idx]
        r = run_iceblood(full_sql)
        got_err = r.returncode != 0
        if want_err != got_err:
            return f"strptime {idx} err mismatch: {full_sql} duck_err={want_err} ours_err={got_err} {r.stderr[:200]}"
        if not want_err:
            line = r.stdout.strip().splitlines()[-1]
            want_line = f"{want[0][0]},{want[0][1]}"
            if line != want_line:
                return f"strptime {idx} mismatch: {full_sql}\n  got ={line!r}\n  want={want_line!r}"
        return None

    with ThreadPoolExecutor(4) as ex:
        for err in ex.map(check_one, range(len(queries))):
            if err:
                failures.append(err)
    return len(queries), failures


def rand_wkt(rng):
    k = rng.choice([
        "pt", "ptz", "ptm", "ptzm", "pt_empty", "line", "line_empty",
        "poly", "poly_hole", "poly_empty", "mpt", "mline", "mpoly", "gc", "gc_empty",
    ])
    c = lambda: f"{rng.randint(-50, 50)}.{rng.randint(0, 9)}"
    if k == "pt": return f"POINT ({c()} {c()})"
    if k == "ptz": return f"POINT Z ({c()} {c()} {c()})"
    if k == "ptm": return f"POINT M ({c()} {c()} {c()})"
    if k == "ptzm": return f"POINT ZM ({c()} {c()} {c()} {c()})"
    if k == "pt_empty": return "POINT EMPTY"
    if k == "line": return f"LINESTRING ({c()} {c()}, {c()} {c()}, {c()} {c()})"
    if k == "line_empty": return "LINESTRING EMPTY"
    if k == "poly":
        x, y = rng.randint(-10, 10), rng.randint(-10, 10)
        return f"POLYGON (({x} {y}, {x+4} {y}, {x+4} {y+4}, {x} {y+4}, {x} {y}))"
    if k == "poly_hole":
        return "POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0), (2 2, 2 4, 4 4, 4 2, 2 2))"
    if k == "poly_empty": return "POLYGON EMPTY"
    if k == "mpt": return f"MULTIPOINT (({c()} {c()}), ({c()} {c()}))"
    if k == "mline": return f"MULTILINESTRING (({c()} {c()}, {c()} {c()}), ({c()} {c()}, {c()} {c()}))"
    if k == "mpoly": return "MULTIPOLYGON (((0 0, 1 0, 1 1, 0 0)), ((2 2, 3 2, 3 3, 2 2)))"
    if k == "gc": return f"GEOMETRYCOLLECTION (POINT ({c()} {c()}), LINESTRING (0 0, 1 1))"
    return "GEOMETRYCOLLECTION EMPTY"


def check_geo_hash(rng):
    """50 random GEOMETRY hash cases (scalar, CRS, NULL, list, struct, map, multi-arg)."""
    exprs = []
    for _ in range(50):
        g1, g2 = rand_wkt(rng), rand_wkt(rng)
        form = rng.choice(["scalar", "crs", "null", "list", "struct", "map", "multi"])
        if form == "scalar":
            exprs.append(f"hash('{g1}'::GEOMETRY)")
        elif form == "crs":
            exprs.append(f"hash('{g1}'::GEOMETRY('OGC:CRS84'))")
        elif form == "null":
            exprs.append("hash(NULL::GEOMETRY)")
        elif form == "list":
            exprs.append(f"hash(['{g1}'::GEOMETRY, '{g2}'::GEOMETRY, NULL])")
        elif form == "struct":
            exprs.append(f"hash({{'a': '{g1}'::GEOMETRY, 'b': 7, 'c': NULL::GEOMETRY}})")
        elif form == "map":
            exprs.append(f"hash(MAP {{'k': '{g1}'::GEOMETRY}})")
        else:
            exprs.append(f"hash('{g1}'::GEOMETRY, '{g2}'::GEOMETRY)")

    sel = "SELECT " + ", ".join(f"{e}::VARCHAR" for e in exprs)
    con = duckdb.connect()
    want = list(con.execute(sel).fetchone())
    r = run_iceblood(sel)
    if r.returncode != 0:
        return len(exprs), [f"geo hash failed: {r.stderr[:300]}"]
    got = r.stdout.strip().splitlines()[-1].split(",")
    failures = []
    for i, (g, w) in enumerate(zip(got, want)):
        if g != w:
            failures.append(f"geo hash {i} mismatch for {exprs[i]}: got={g} want={w}")
    return len(exprs), failures


def main():
    t0 = time.monotonic()
    rng = random.Random(SEED)
    work = tempfile.mkdtemp(prefix="iceblood-small-diff-")
    try:
        n1, f1 = check_copy_zones(rng, work)
        n2, f2 = check_step_zero(rng)
        n3, f3 = check_strptime(rng)
        n4, f4 = check_geo_hash(rng)
        all_f = f1 + f2 + f3 + f4
        elapsed = time.monotonic() - t0
        for msg in all_f[:20]:
            print("FAIL:", msg)
        print(
            f"seed={SEED}: copy_zones={n1} ({len(f1)} bad), step0={n2} ({len(f2)} bad), "
            f"strptime={n3} ({len(f3)} bad), geo_hash={n4} ({len(f4)} bad) in {elapsed:.1f}s"
        )
        sys.exit(1 if all_f else 0)
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
