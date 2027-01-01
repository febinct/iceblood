#!/usr/bin/env python3
"""How much faster a query is scattered over three `iceblood serve` nodes than on one, on one machine that stands in for four.

Each server is a machine of its own: `--workers` threads, and an s3sim of its own as its link to the store, with the
first-byte latency and the bandwidth of one (`--latency-us`, `--mbps` for each connection, `--link-mbps` for all of
them). The solo server and the coordinator are alike; the coordinator attaches the three nodes and scatters over them.
Every query runs cold, on servers started afresh, and then warm, the best of `--runs`; both answers must be the solo
server's. For each run it prints the seconds, the bytes and requests of all the stores together, and the speedup.

The table is written once into `--data` and used again by later runs with the same `--rows` and `--files`.

Usage: python3 tests/scatter/bench.py ICEBLOOD S3SIM [--data DIR] [--rows MILLIONS] [--files N] [--workers W] [--runs R]
       [--latency-us US] [--mbps MB] [--link-mbps MB] [--only Q1,Q4]
"""
import argparse, shutil, json, os, signal, socket, subprocess, sys, tempfile, time, urllib.error, urllib.request
import pyarrow.ipc as ipc

ap = argparse.ArgumentParser()
ap.add_argument('binary')
ap.add_argument('s3sim')
ap.add_argument('--data', default=None, help='where the table is kept between runs (default: a new directory)')
ap.add_argument('--rows', type=float, default=12, help='millions of rows')
ap.add_argument('--files', type=int, default=24, help='data files, one for each insert')
ap.add_argument('--workers', type=int, default=3, help="threads of each server: a machine's cores")
ap.add_argument('--runs', type=int, default=3, help='warm runs of each query, the best counts')
ap.add_argument('--latency-us', type=int, default=15000, help="the store's first-byte latency")
ap.add_argument('--mbps', type=int, default=90, help='megabytes a second of each connection to the store')
ap.add_argument('--link-mbps', type=int, default=600, help="megabytes a second of all of one server's connections")
ap.add_argument('--only', default='', help='the queries to run, by name')
ap.add_argument('--compact', action='store_true', help="the table's manifests rewritten into few, as maintenance leaves them, not one for each commit")
ap.add_argument('--by-files', action='store_true', help="nodes allow paths, so fragments name the table by its metadata file, which they read without asking the store again")
ap.add_argument('--nodes-trust', action='store_true', help="nodes keep what they cached without asking the store again: what a pinned snapshot would allow")
ap.add_argument('--explain', action='store_true', help="print the coordinator's EXPLAIN ANALYZE of each query, warm")
A = ap.parse_args()
BIN, S3SIM = os.path.abspath(A.binary), os.path.abspath(A.s3sim)
WH = 's3://wh/lake'
PROCS = []

QUERIES = [
    ('count', "SELECT count(*) FROM s.t"),
    ('sums', "SELECT sum(v), avg(x), min(d), max(d), count(s) FROM s.t WHERE h <> 3"),
    ('groups', "SELECT g, count(*), sum(v), avg(x), min(k), max(k) FROM s.t GROUP BY g ORDER BY g"),
    ('many groups', "SELECT k % 200000 AS b, count(*), sum(v) FROM s.t GROUP BY b ORDER BY b LIMIT 20"),
    ('join', "SELECT d.label, count(*), sum(t.v), avg(t.x) FROM s.t t JOIN s.dim d ON t.h = d.h GROUP BY d.label ORDER BY d.label"),
    ('semi', "SELECT count(*), sum(v) FROM s.t WHERE g IN (SELECT g FROM s.keys)"),
    ('top', "SELECT k, g, v, s FROM s.t ORDER BY v DESC, k LIMIT 100"),
    ('text', "SELECT count(*) FROM s.t WHERE s LIKE '%7a7%'"),
    ('few rows', "SELECT count(*), sum(v) FROM s.t WHERE k BETWEEN 1000000 AND 1001000"),
    ('distinct', "SELECT count(DISTINCT g), count(DISTINCT h) FROM s.t"),
]


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def wait_http(url, tries=400):
    for _ in range(tries):
        try:
            urllib.request.urlopen(url, timeout=1).read()
            return
        except OSError:
            time.sleep(0.05)
    sys.exit(f'{url} did not come up')


def post(url):
    urllib.request.urlopen(urllib.request.Request(url, method='POST'), timeout=10).read()


def store_env(port):
    return dict(os.environ, AWS_ENDPOINT_URL=f'http://127.0.0.1:{port}', AWS_ACCESS_KEY_ID='k', AWS_SECRET_ACCESS_KEY='s', AWS_REGION='us-east-1')


class Store:
    """An s3sim over the shared root: one server's link to the store."""
    def __init__(self, root, limited):
        self.port = free_port()
        args = [S3SIM, '--port', str(self.port)]
        if limited: args += ['--latency-us', str(A.latency_us), '--conn-mbps', str(A.mbps), '--total-mbps', str(A.link_mbps)]
        PROCS.append(subprocess.Popen(args + [root], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True))
        wait_http(f'http://127.0.0.1:{self.port}/_sim/stats')

    def reset(self): post(f'http://127.0.0.1:{self.port}/_sim/reset')

    def stats(self): return json.loads(urllib.request.urlopen(f'http://127.0.0.1:{self.port}/_sim/stats', timeout=5).read())


class Server:
    def __init__(self, store, init=None, paths=False):
        self.store, self.init, self.paths, self.port, self.proc = store, init, paths, free_port(), None

    def start(self):
        args = [BIN, 'serve', '--folder', WH, '--listen', f'127.0.0.1:{self.port}', '--workers', str(A.workers)]
        args += ['--init', self.init] if self.init else ['--no-init']
        if self.paths: args.append('--allow-paths')
        self.proc = subprocess.Popen(args, env=store_env(self.store.port), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                     start_new_session=True)
        PROCS.append(self.proc)
        wait_http(f'http://127.0.0.1:{self.port}/v1/server')

    def stop(self):
        if self.proc is None: return
        try: os.killpg(self.proc.pid, signal.SIGKILL)
        except ProcessLookupError: pass
        self.proc.wait(timeout=10)
        self.proc = None

    def query(self, sql):
        """(seconds, rows as tuples, error)."""
        t = time.perf_counter()
        try:
            with urllib.request.urlopen(urllib.request.Request(f'http://127.0.0.1:{self.port}/v1/query', data=sql.encode(), method='POST'),
                                        timeout=600) as r:
                table = ipc.open_stream(r).read_all()
        except urllib.error.HTTPError as e:
            return time.perf_counter() - t, None, e.read().decode()[:300]
        return time.perf_counter() - t, [tuple(row.values()) for row in table.to_pylist()], ''


def cli(store, sql):
    p = subprocess.run([BIN, '--folder', WH, '--no-init', sql], capture_output=True, text=True, env=store_env(store.port))
    if p.returncode: sys.exit(f'setup failed: {sql}: {p.stderr.strip()}')


def make_data(root, store):
    rows = int(A.rows * 1_000_000)
    per = rows // A.files
    print(f'writing {rows:,} rows in {A.files} files', flush=True)
    cli(store, "CREATE TABLE s.t (k BIGINT, g VARCHAR, h INT, v BIGINT, x DECIMAL(12, 2), d DATE, s VARCHAR)")
    for f in range(A.files):
        lo, hi = f * per, (f + 1) * per
        cli(store, f"INSERT INTO s.t SELECT i, 'g' || (i % 100)::VARCHAR, (i % 10)::INT, (i * 7919) % 100003, (i % 997) * 1.25, "
                   f"DATE '2026-01-01' + (i % 365)::INT, md5(i::VARCHAR) FROM range({lo}, {hi}) r(i)")
    cli(store, "CREATE TABLE s.dim (h INT, label VARCHAR)")
    cli(store, "INSERT INTO s.dim VALUES " + ', '.join(f"({h}, 'label {h % 4}')" for h in range(0, 10, 2)))
    cli(store, "CREATE TABLE s.keys (g VARCHAR)")
    cli(store, "INSERT INTO s.keys VALUES " + ', '.join(f"('g{i}')" for i in range(0, 100, 7)))
    with open(os.path.join(root, 'made'), 'w') as f: f.write(f'{A.rows} {A.files}\n')


def plan_of(server, sql):
    _, rows, err = server.query('EXPLAIN ANALYZE ' + sql)
    return err if rows is None else '\n'.join(str(c) for r in rows for c in r)


def main():
    data = os.path.abspath(A.data) if A.data else tempfile.mkdtemp(prefix='iceblood-bench-')
    root = os.path.join(data, f'rows{A.rows:g}m-files{A.files}')
    os.makedirs(os.path.join(root, 'wh'), exist_ok=True)
    if not os.path.exists(os.path.join(root, 'made')):
        make_data(root, Store(root, limited=False))
    if A.compact:
        plain, root = root, root + '-compact'
        if not os.path.exists(os.path.join(root, 'made')):
            shutil.rmtree(root, ignore_errors=True)
            # A clone of the files where the disk can, so the copy takes no room until it changes.
            subprocess.run(['cp', '-cR', plain, root] if sys.platform == 'darwin' else ['cp', '-R', '--reflink=auto', plain, root], check=True)
            os.remove(os.path.join(root, 'made'))
            cli(Store(root, limited=False), "CALL system.rewrite_manifests(table => 's.t')")
            with open(os.path.join(root, 'made'), 'w') as f: f.write(f'{A.rows} {A.files} compact\n')
    stores = {name: Store(root, limited=True) for name in ['solo', 'coord', 'n1', 'n2', 'n3']}
    trust = None
    if A.nodes_trust or A.by_files:
        trust = os.path.join(data, 'node.sql')
        with open(trust, 'w') as f: f.write("SET validate_external_file_cache = 'NO_VALIDATION';\n")
    nodes = [Server(stores[n], trust, paths=A.by_files) for n in ['n1', 'n2', 'n3']]
    for n in nodes: n.start()
    init = os.path.join(data, 'coordinator.sql')
    with open(init, 'w') as f:
        for i, n in enumerate(nodes): f.write(f"ATTACH 'http://127.0.0.1:{n.port}' AS n{i + 1} (TYPE iceblood);\n")
        f.write("SET scatter_servers = 'n1, n2, n3';\n")
        if not A.by_files: f.write("SET scatter_metadata_files = false;\n")
    solo, coord = Server(stores['solo']), Server(stores['coord'], init)
    solo.start()
    coord.start()
    plan = plan_of(coord, QUERIES[2][1])
    if 'REMOTE n' not in plan: sys.exit(f"the coordinator doesn't scatter:\n{plan[-1500:]}")
    print(f"{A.rows:g}M rows in {A.files} files; servers of {A.workers} workers; store {A.latency_us / 1000:g} ms, "
          f"{A.mbps} MB/s a connection, {A.link_mbps} MB/s a server", flush=True)
    print(f"{'query':<12} {'run':<5} {'solo s':>8} {'scatter s':>10} {'speedup':>8}   {'solo MB/req':>12} {'scatter MB/req':>15}", flush=True)
    only = [q.strip() for q in A.only.split(',') if q.strip()]
    failed, ratios = 0, {'cold': [], 'warm': []}

    def measure(who, stores_of, sql):
        for st in stores_of: st.reset()
        secs, rows, err = who.query(sql)
        s = [st.stats() for st in stores_of]
        return secs, rows, err, sum(x['bytes'] for x in s) / 1e6, sum(x['gets'] + x['heads'] + x['lists'] for x in s)

    for name, sql in QUERIES:
        if only and name not in only: continue
        # Cold: servers started afresh, with nothing kept of the table.
        for srv in [solo, coord] + nodes: srv.stop()
        for srv in nodes + [solo, coord]: srv.start()
        all_stores = list(stores.values())
        cluster_stores = [stores[n] for n in ['coord', 'n1', 'n2', 'n3']]
        runs = []
        a = measure(solo, [stores['solo']], sql)
        b = measure(coord, cluster_stores, sql)
        runs.append(('cold', a, b))
        best_a, best_b = None, None
        for _ in range(A.runs):
            a = measure(solo, [stores['solo']], sql)
            b = measure(coord, cluster_stores, sql)
            if best_a is None or a[0] < best_a[0]: best_a = a
            if best_b is None or b[0] < best_b[0]: best_b = b
        runs.append(('warm', best_a, best_b))
        for kind, a, b in runs:
            same = a[1] == b[1] and a[1] is not None
            if not same:
                failed += 1
                print(f'FAIL  {name} {kind}: the scattered answer differs: {str(b[1])[:200] if b[1] is not None else b[2]} != {str(a[1])[:200] if a[1] is not None else a[2]}')
            ratio = a[0] / b[0] if b[0] > 0 else 0
            ratios[kind].append(ratio)
            print(f"{name:<12} {kind:<5} {a[0]:>8.3f} {b[0]:>10.3f} {ratio:>7.2f}x   {a[3]:>6.1f}/{a[4]:<5} {b[3]:>8.1f}/{b[4]:<5}", flush=True)
        if A.explain: print(plan_of(coord, sql), flush=True)
        _ = all_stores
    for kind, rs in ratios.items():
        if rs:
            g = 1.0
            for r in rs: g *= r
            print(f'geometric mean speedup, {kind}: {g ** (1 / len(rs)):.2f}x over {len(rs)} queries')
    print('all answers the same' if failed == 0 else f'{failed} answers differ')
    return failed


code = 1
try:
    code = main()
finally:
    for p in PROCS:
        try: os.killpg(p.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError, OSError): p.kill()
sys.exit(1 if code else 0)
