"""Lost-wakeup stress test: thousands of concurrent short queries on few and on many workers, none hanging.

    wakeups.py ICEBLOOD [RUNS_PER_MODE]

Starts `iceblood serve` with few workers (2) and with many workers (16), then fires concurrent distinct short
queries (pruned multi-file scans, selective aggregations, ORDER BY ... LIMIT, empty results, cache on and off)
from many clients at once with tight per-request timeouts, plus rapid multi-statement CLI batches. Every request
carries a distinct query so equal-query deduplication cannot coalesce concurrent runs. Every answer must match
DuckDB and no query may hang. Needs pyarrow, duckdb, numpy.
"""
import concurrent.futures
import http.client
import json
import os
import socket
import subprocess
import sys
import tempfile
import time

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

ICE = os.path.abspath(sys.argv[1])
RUNS = int(sys.argv[2]) if len(sys.argv) > 2 else 1500
ENV = {k: v for k, v in os.environ.items() if not k.startswith("ICEBERG_") and "proxy" not in k.lower()}


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def make_files(folder):
    """24 small Parquet files with disjoint key ranges so short queries prune most files and leave few row groups."""
    rng = np.random.default_rng(7)
    for f in range(24):
        n = 4000
        lo = f * 1000
        k = lo + rng.integers(0, 1000, size=n)
        g = rng.integers(0, 40, size=n)
        s = pa.array([f"u{x % 60}" for x in k])
        tbl = pa.table({"k": pa.array(k, pa.int64()), "g": pa.array(g, pa.int32()), "s": s})
        pq.write_table(tbl, f"{folder}/f_{f:02d}.parquet", row_group_size=2000)


class Server:
    def __init__(self, folder, workers, *extra):
        self.port = free_port()
        cmd = [
            ICE, "serve",
            "--listen", f"127.0.0.1:{self.port}",
            "--no-init",
            "--temp", folder,
            "--allow-paths",
            "--workers", str(workers),
            "--queries", "8",
            *extra,
        ]
        self.err_path = f"{folder}/srv_{workers}_{self.port}.err"
        self.err_file = open(self.err_path, "wb")
        self.process = subprocess.Popen(cmd, env=ENV, stderr=self.err_file)
        for _ in range(150):
            if self.process.poll() is not None:
                self.err_file.close()
                err = open(self.err_path, errors="replace").read()
                sys.exit(f"server with --workers {workers} exited ({self.process.returncode}): {err[-500:]}")
            try:
                self.ask("GET", "/v1/server")
                return
            except OSError:
                time.sleep(0.05)
        self.process.terminate()
        self.err_file.close()
        sys.exit(f"server with --workers {workers} failed to start")

    def ask(self, method, path, body="", timeout=15):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        try:
            c.request(method, path, body)
            r = c.getresponse()
            data = r.read()
        finally:
            c.close()
        if r.status != 200:
            raise RuntimeError(f"HTTP {r.status}: {data[:300]!r}")
        if data[:1] != b"\xff":
            return json.loads(data)
        tbl = pa.ipc.open_stream(data).read_all()
        return [tuple(row) for row in zip(*[col.to_pylist() for col in tbl.columns])]

    def close(self):
        self.process.terminate()
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
        self.err_file.close()


def tagged_sql(base_sql, req_id):
    """Injects a distinct projected literal so equal-query deduplication never merges concurrent requests."""
    return f"SELECT {req_id} AS req_id, * FROM ({base_sql}) _q"


def stress_server(folder, workers, queries, expected, total_runs, *extra):
    srv = Server(folder, workers, *extra)
    t0 = time.monotonic()
    try:
        def client_loop(cid):
            per = total_runs // 12 + (1 if cid < total_runs % 12 else 0)
            for j in range(per):
                req_id = cid * 100000 + j
                idx = (cid * 7 + j) % len(queries)
                sql = tagged_sql(queries[idx], req_id)
                got = srv.ask("POST", "/v1/query", sql, timeout=15)
                want = [(req_id, *row) for row in expected[idx]]
                if got != want:
                    raise AssertionError(f"workers={workers} q#{idx} req={req_id} mismatch: got={got[:5]} want={want[:5]}")
            return per

        with concurrent.futures.ThreadPoolExecutor(max_workers=12) as pool:
            futs = [pool.submit(client_loop, i) for i in range(12)]
            done = sum(f.result() for f in futs)
    finally:
        srv.close()
    dt = time.monotonic() - t0
    print(f"serve workers={workers} extra={list(extra)}: {done} distinct concurrent queries ok in {dt:.2f}s", flush=True)


def stress_cli(queries, workers_list, runs_each):
    for w in workers_list:
        for extra in ([], ["--cache-memory", "0"]):
            script = "; ".join(queries[i % len(queries)] for i in range(runs_each))
            t0 = time.monotonic()
            proc = subprocess.run(
                [ICE, "--no-init", "--mode", "trash", "--workers", str(w), *extra, script],
                env=ENV, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, timeout=60,
            )
            if proc.returncode != 0:
                sys.exit(f"cli workers={w} extra={extra} failed ({proc.returncode}): {proc.stderr[-500:]}")
            dt = time.monotonic() - t0
            print(f"cli   workers={w} extra={extra}: {runs_each} back-to-back queries ok in {dt:.2f}s", flush=True)


def main():
    with tempfile.TemporaryDirectory(prefix="iceblood-wakeups-") as d:
        make_files(d)
        glob = f"read_parquet('{d}/f_*.parquet')"
        queries = [
            f"SELECT COUNT(*) AS c FROM {glob} WHERE k BETWEEN 5100 AND 5400",
            f"SELECT s, COUNT(*) AS c FROM {glob} WHERE k BETWEEN 12000 AND 12999 AND g < 15 GROUP BY s ORDER BY c DESC, s LIMIT 5",
            f"SELECT g, COUNT(*) AS c FROM {glob} WHERE k BETWEEN 20000 AND 21500 GROUP BY g ORDER BY c DESC, g LIMIT 5 OFFSET 10",
            f"SELECT COUNT(*) AS c FROM {glob} WHERE k < 0",
            f"SELECT k, s FROM {glob} WHERE k BETWEEN 3000 AND 3500 ORDER BY k LIMIT 10",
            f"SELECT COUNT(*) AS c FROM {glob} WHERE g = 7",
        ]
        con = duckdb.connect()
        expected = [con.execute(q).fetchall() for q in queries]
        con.close()

        # Distinct concurrent server stress on few workers (2) and many workers (16), cache on and cache off.
        stress_server(d, 2, queries, expected, RUNS)
        stress_server(d, 16, queries, expected, RUNS)
        stress_server(d, 16, queries, expected, RUNS // 2, "--cache-memory", "0")
        # Rapid single-process CLI batches across few and many workers.
        stress_cli(queries, [2, 4, 16], max(200, RUNS // 5))


if __name__ == "__main__":
    main()
