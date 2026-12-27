"""held_texts.py BIN SEED N: grouped long texts in `iceblood serve` against DuckDB with shared decompressed pages held in place.
Covers multiple concurrent clients sharing `/dev/shm` pages, small `--cache-memory` eviction while pages are mapped, small `--memory`
spilling, mid-query cancels, runtime errors, early LIMIT, and verifying no `/dev/shm` mappings remain open after queries finish."""
import concurrent.futures
import glob
import http.client
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import duckdb
import pyarrow.ipc as ipc
import pyarrow.parquet as pq

BIN = os.path.abspath(sys.argv[1])
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 1
N = int(sys.argv[3]) if len(sys.argv) > 3 else 24
IS_LINUX = sys.platform == "linux"

R = random.Random(SEED)
db = duckdb.connect()
db_lock = threading.Lock()
home = tempfile.mkdtemp(prefix="iceblood-srv-held-")


def child_pids(parent_pid):
    out = []
    if not IS_LINUX:
        return out
    try:
        for tid in os.listdir(f"/proc/{parent_pid}/task"):
            try:
                for c in open(f"/proc/{parent_pid}/task/{tid}/children").read().split():
                    out.append(int(c))
            except OSError:
                pass
    except OSError:
        pass
    return sorted(set(out))


def shm_pages(server_pid):
    if not IS_LINUX:
        return 0, 0
    total = files = 0
    for d in glob.glob(f"/dev/shm/iceblood-cache-{server_pid}-*"):
        for root, _, names in os.walk(d):
            for name in names:
                if not name.endswith("-p"):
                    continue
                try:
                    total += os.path.getsize(os.path.join(root, name))
                    files += 1
                except OSError:
                    pass
    return total, files


def open_shm_maps(server_pid):
    if not IS_LINUX:
        return 0
    count = 0
    for pid in child_pids(server_pid):
        try:
            with open(f"/proc/{pid}/maps") as f:
                for line in f:
                    if "/dev/shm/iceblood-cache-" in line:
                        count += 1
        except OSError:
            pass
    return count


def start_server(extra):
    with socket.create_server(("127.0.0.1", 0)) as s:
        port = s.getsockname()[1]
    folder = tempfile.mkdtemp(prefix="iceblood-srv-folder-", dir=home)
    proc = subprocess.Popen(
        [BIN, "serve", "--no-init", "--allow-paths", "--folder", folder, "--listen", f"127.0.0.1:{port}", *extra],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return proc, port
        except OSError:
            if proc.poll() is not None:
                raise RuntimeError(f"server exited early: {proc.stderr.read().decode('utf-8', 'replace')}")
            time.sleep(0.05)
    proc.kill()
    raise RuntimeError("server start timeout")


def ask(port, sql, headers=None, timeout=120):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        c.request("POST", "/v1/query", sql.encode(), headers or {})
        r = c.getresponse()
        body = r.read()
        return r.status, body
    finally:
        c.close()


def rows_of(body):
    t = ipc.open_stream(body).read_all()
    cols = [t.column(i).to_pylist() for i in range(t.num_columns)]
    return [tuple("" if v is None else str(v) for v in row) for row in zip(*cols)]


def clean_duck(rows):
    return [tuple("" if v is None else str(v) for v in row) for row in rows]


def build_files():
    paths = []
    # Four Parquet files with large plain and dictionary text pages (>64 KiB so pages are holdable and shareable).
    specs = [
        (260_000, "hash(i) % 80000", 120, False, "zstd"),
        (260_000, "case when hash(i) % 5 = 0 then hash(i + 1) % 40 else i end", 110, False, "snappy"),
        (220_000, "hash(i) % 60000", 90, ["k", "s"], "lz4"),
        (260_000, "hash(i) % 90000", 130, False, "zstd"),
    ]
    for f, (rows, key, pad, use_dict, codec) in enumerate(specs):
        path = os.path.join(home, f"t{f}.parquet")
        null_pct = R.choice([0, 3])
        empty_pct = R.choice([0, 2, 20])
        prefix = R.choice(["http://", "é/", ""])
        text = (
            f"case when hash(i * 7 + {f}) % 100 < {null_pct} then null "
            f"when hash(i * 11 + {f}) % 100 < {empty_pct} then '' "
            f"else '{prefix}{f}/' || ({key}) || repeat('x', (hash({key} + 1) % {pad + 1})::int) end"
        )
        tbl = db.sql(
            f"select i::bigint i, {text} s, (hash(i) % 1000)::int v, (hash(i) % 7)::int k, "
            f"md5((i + {f} * 1000000)::varchar) u from range({rows}) r(i)"
        ).to_arrow_table()
        pq.write_table(
            tbl,
            path,
            compression=codec,
            use_dictionary=use_dict,
            data_page_version="1.0",
            data_page_size=R.choice([120_000, 300_000]),
            row_group_size=R.choice([80_000, 130_000]),
        )
        paths.append(f"'{path}'")
    # Files modified less than 2 s ago are not cached.
    time.sleep(2.2)
    return paths


def make_query(paths):
    file = R.choice(paths)
    by = R.choice(["c", "c", "t"])
    where = R.choice(["", "", "", " where s <> ''", " where k < 3", " where v < 50", f" where i > {R.randrange(40_000)}"])
    key = R.choice(["s", "s", "s", "u"])
    prefix = R.choice(["", "1 one, "])
    extra_agg = R.choice(["", ", max(i) m", ", count(s) cs"])
    groups = f"select {prefix}{key} s, count(*) c, sum(v) t{extra_agg} from {file}{where} group by {key}"
    having = R.choice(["", "", f" having count(*) > {R.choice([1, 2])}"])
    tie = R.choice(["", ", s nulls last", ", s nulls last"])
    lim = R.choice([1, 10, 10, 100])
    q = f"{groups}{having} order by {by} desc nulls last{tie} limit {lim}"
    return q, groups, by, prefix != "", tie == ""


def check_answer(got, want, groups, by, has_one, has_ties):
    if got == want or not has_ties:
        return got == want
    at = 1 if has_one else 0
    col = at + (1 if by == "c" else 2)
    if len(got) != len(want) or [r[col] for r in got] != [r[col] for r in want]:
        return False
    if len(set(r[at] for r in got)) < len(got) - 1:
        return False
    with db_lock:
        db.execute("create or replace temp table got (s varchar)")
        db.executemany("insert into got values (?)", [(r[at],) for r in got])
        full = set(clean_duck(db.execute(f"select * from ({groups}) where coalesce(s, '') in (select s from got)").fetchall()))
    return all(r in full for r in got)


ok = bad = 0
try:
    paths = build_files()
    queries = []
    for _ in range(N):
        q, groups, by, has_one, has_ties = make_query(paths)
        want = clean_duck(db.execute(q).fetchall())
        queries.append((q, groups, by, has_one, has_ties, want))

    # Phase 1: Multi-client server sharing /dev/shm pages across engines + cancels + errors + early LIMIT.
    srv, port = start_server(["--workers", "2", "--queries", "4", "--cache-memory", "300", "--memory", "600"])
    try:
        # Warm multiple engines concurrently on the same files with distinct limits (so twins don't coalesce them)
        # so shared pages move into /dev/shm.
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
            for p in paths[:2]:
                for _ in range(4):
                    futs = [
                        ex.submit(ask, port, f"select s, count(*) c from {p} group by s order by c desc, s nulls last limit {10 + i}")
                        for i in range(4)
                    ]
                    for fu in futs:
                        st, _ = fu.result()
                        assert st == 200, f"warmup failed: {st}"

        if IS_LINUX:
            pbytes, pfiles = shm_pages(srv.pid)
            assert pfiles > 0 and pbytes > 0, f"expected shared /dev/shm pages, got {pbytes} bytes ({pfiles} files)"

        # Concurrent DuckDB-checked random queries across 4 clients.
        def run_one(item):
            q, groups, by, has_one, has_ties, want = item
            st, body = ask(port, q)
            if st != 200:
                return False, f"HTTP {st}: {body[:200]}"
            got = rows_of(body)
            if not check_answer(got, want, groups, by, has_one, has_ties):
                return False, f"mismatch on {q}: got={got[:2]} want={want[:2]}"
            return True, ""

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
            for passed, msg in ex.map(run_one, queries):
                if passed:
                    ok += 1
                else:
                    bad += 1
                    print("BAD phase1", msg, flush=True)

        # Early LIMIT without ORDER BY.
        st, _ = ask(port, f"select s, count(*) from {paths[0]} group by s limit 5")
        assert st == 200, f"early LIMIT failed: {st}"

        # Runtime error mid-scan while text column is held (cast failure on another column).
        st, _ = ask(port, f"select s, count(*) from {paths[0]} where cast(u as bigint) > 0 group by s limit 10")
        assert st != 200, "expected cast error mid-scan"

        # Mid-query cancels while reading shared mapped pages.
        heavy = f"select s, count(*) c from {paths[0]} group by s order by c desc limit 10"
        for i in range(4):
            qid = f"held-cancel-{SEED}-{i}"
            def fire(q_id=qid):
                try:
                    ask(port, heavy, {"Iceblood-Query-Id": q_id})
                except OSError:
                    pass
            th = threading.Thread(target=fire)
            th.start()
            time.sleep(0.005 + i * 0.01)
            c = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
            try:
                c.request("DELETE", f"/v1/query/{qid}")
                c.getresponse().read()
            finally:
                c.close()
            th.join(timeout=15)

        # Verify server still returns exact answers and holds 0 leaked /dev/shm mappings.
        passed, msg = run_one(queries[0])
        if not passed:
            bad += 1
            print("BAD post-cancel", msg, flush=True)
        leaked = open_shm_maps(srv.pid)
        assert leaked == 0, f"leaked {leaked} /dev/shm mappings after phase 1"
    finally:
        srv.terminate()
        srv.wait(timeout=15)

    # Phase 2: Eviction while pages are held (tiny --cache-memory) + spilling (tiny --memory).
    srv2, port2 = start_server(["--workers", "2", "--queries", "3", "--cache-memory", "35", "--memory", "45"])
    try:
        evict_items = queries[: max(8, N // 2)]
        with concurrent.futures.ThreadPoolExecutor(max_workers=3) as ex:
            futs = [ex.submit(ask, port2, item[0]) for item in evict_items]
            for item, fu in zip(evict_items, futs):
                q, groups, by, has_one, has_ties, want = item
                st, body = fu.result()
                if st != 200:
                    bad += 1
                    print("BAD phase2", st, body[:200], flush=True)
                    continue
                got = rows_of(body)
                if check_answer(got, want, groups, by, has_one, has_ties):
                    ok += 1
                else:
                    bad += 1
                    print("BAD phase2 mismatch", q, got[:2], want[:2], flush=True)
        leaked2 = open_shm_maps(srv2.pid)
        assert leaked2 == 0, f"leaked {leaked2} /dev/shm mappings after phase 2 (eviction + spill)"
    finally:
        srv2.terminate()
        srv2.wait(timeout=15)
finally:
    shutil.rmtree(home, ignore_errors=True)

print(f"{SEED} ok {ok} bad {bad}")
sys.exit(bad > 0)
