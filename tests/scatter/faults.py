#!/usr/bin/env python3
"""Scattered queries while nodes and their storage fail, against the same queries on one node.

Each node reads the warehouse through an s3sim of its own, so that one node's storage can be slowed down or made to fail
(`/_sim/set`). Whatever fails, a scattered query gives the single-node answer or fails with an error: never another answer,
and never hangs. Slow storage and storage that fails now and then are retried to the answer; a node that stops fails the
queries it was in, and one that comes back is used again; a commit while fragments run goes through and leaves their answer
as it was. Faults that come in the middle of a query wait for a fragment to read, not for a time, and the test checks the
query was still running. A commit after planning and before the nodes begin, while they are frozen, stays unseen.

Usage: python3 tests/scatter/faults.py /path/to/iceblood /path/to/s3sim
"""
import re, os, shutil, signal, socket, subprocess, sys, tempfile, threading, time, urllib.request

if len(sys.argv) < 3: sys.exit('usage: python3 tests/scatter/faults.py ICEBLOOD S3SIM')
BIN, S3SIM = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
WH = 's3://wh/lake'
# A server whose storage always fails gives up after about 70 s of retries; a scattered query asks a few more times.
LIMIT_S = 180
FAILED = 0
PROCS = []


def check(label, ok, detail: object = '') -> None:
    global FAILED
    if not ok: FAILED += 1
    print(f"{'ok    ' if ok else 'FAIL  '}{label}" + ('' if ok else f': {str(detail)[:600]}'), flush=True)


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def wait_http(url):
    for _ in range(200):
        try:
            urllib.request.urlopen(url, timeout=1).read()
            return
        except OSError:
            time.sleep(0.05)
    sys.exit(f'{url} did not come up')


def store_env(port):
    return dict(os.environ, AWS_ENDPOINT_URL=f'http://127.0.0.1:{port}', AWS_ACCESS_KEY_ID='k', AWS_SECRET_ACCESS_KEY='s', AWS_REGION='us-east-1')


def start_store(root):
    port = free_port()
    p = subprocess.Popen([S3SIM, '--port', str(port), root], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    PROCS.append(p)
    wait_http(f'http://127.0.0.1:{port}/_sim/stats')
    return port


def knobs(port, **k):
    q = '&'.join(f"{a.replace('_', '-')}={b}" for a, b in k.items())
    urllib.request.urlopen(urllib.request.Request(f'http://127.0.0.1:{port}/_sim/set?{q}', method='POST'), timeout=5).read()


class Node:
    def __init__(self, root, extra=None):
        self.store, self.extra = start_store(root), extra or ['--no-init']
        self.port = free_port()
        self.proc = None
        self.start()

    def start(self):
        self.proc = subprocess.Popen([BIN, 'serve', '--folder', WH, '--listen', f'127.0.0.1:{self.port}'] + self.extra,
                                     env=store_env(self.store), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        PROCS.append(self.proc)
        wait_http(f'http://127.0.0.1:{self.port}/v1/server')

    def signal(self, sig):
        p = self.proc
        assert p is not None
        os.killpg(p.pid, sig)

    def kill(self):
        # The front and its engines, as a machine that goes away.
        p = self.proc
        assert p is not None
        try: os.killpg(p.pid, signal.SIGKILL)
        except ProcessLookupError: pass
        p.wait(timeout=10)


def cli(store, sql, init=None):
    """(exit code, rows, error, seconds); exit code None when it didn't end in time."""
    args = [BIN, '--folder', WH] + (['--init', init] if init else ['--no-init']) + [sql]
    t = time.time()
    try:
        p = subprocess.run(args, capture_output=True, text=True, timeout=LIMIT_S, env=store_env(store))
    except subprocess.TimeoutExpired:
        return None, '', 'no answer in time', time.time() - t
    rows = '\n'.join(l for l in p.stdout.splitlines() if not l.startswith('time_us='))
    return p.returncode, rows, p.stderr.strip(), time.time() - t


def right_or_failed(label, got, want, exact=False):
    """Never another answer and never a hang; with `exact`, the answer itself."""
    code, rows, err, secs = got
    if code is None: check(f'{label}: ends', False, f'still running after {LIMIT_S} s'); return
    if code == 0: check(f'{label}: the single-node answer', rows == want, f'{rows!r} != {want!r}')
    else: check(f'{label}: an answer, not an error' if exact else f'{label}: fails with an error, not another answer', not exact and len(err) > 0, err)
    print(f'        {"answered" if code == 0 else "failed: " + err[:160]} in {secs:.1f} s', flush=True)


QUERIES = [
    "SELECT g, count(*), sum(v), avg(x), min(d), max(d) FROM s.t GROUP BY g ORDER BY g",
    "SELECT d.label, count(*), sum(t.v) FROM s.t t JOIN s.dim d ON t.h = d.h GROUP BY d.label ORDER BY d.label",
    "SELECT k, v FROM s.t ORDER BY v DESC, k LIMIT 7",
]


def asked(store):
    """Whether the store has been asked for anything since its last reset: a server keeps the data files it has read, so
    a fragment may read only its table's metadata."""
    log = urllib.request.urlopen(f'http://127.0.0.1:{store}/_sim/log', timeout=5).read().decode()
    return any(l.split()[1:2] == ['GET'] for l in log.splitlines())


def during(store, q, init, stores, act):
    """Runs `q` and, once one of `stores` is asked for something by a fragment, `act()`; checks that `q` was still running then.
    Gives `q`'s result. Waiting for a read, not for a time, keeps the fault in the middle of the query however fast it is."""
    for st in stores:
        urllib.request.urlopen(urllib.request.Request(f'http://127.0.0.1:{st}/_sim/reset', method='POST'), timeout=5).read()
    out = {}
    t = threading.Thread(target=lambda: out.setdefault('r', cli(store, q, init)))
    t.start()
    while t.is_alive() and not any(asked(st) for st in stores): time.sleep(0.02)
    running = t.is_alive()
    act()
    t.join()
    check('the query is still running when the fault comes, its fragments reading', running, f"it ended in {out['r'][3]:.1f} s")
    return out['r']


def main():
    tmp = tempfile.mkdtemp(prefix='iceblood-faults-')
    TMP.append(tmp)
    root = os.path.join(tmp, 'store')
    os.makedirs(os.path.join(root, 'wh'))
    coord_store = start_store(root)
    setup = ["CREATE TABLE s.t (k BIGINT, g VARCHAR, h INT, v BIGINT, x DECIMAL(12, 2), d DATE)"]
    for b in range(9):
        setup.append(f"INSERT INTO s.t SELECT i, ['a','b','c','d'][1 + i % 4], (i % 3)::INT, (i * 7) % 1000, (i % 97) * 1.25, DATE '2026-01-01' + (i % 120)::INT FROM range({b * 20000}, {(b + 1) * 20000}) r(i)")
    setup += ["DELETE FROM s.t WHERE k % 37 = 0",
              "CREATE TABLE s.dim (h INT, label VARCHAR)", "INSERT INTO s.dim VALUES (0, 'zero'), (1, 'one'), (NULL, 'none')"]
    for q in setup:
        code, _, err, _ = cli(coord_store, q)
        if code: sys.exit(f'setup failed: {q}: {err}')
    nodes = [Node(root) for _ in range(3)]
    init = os.path.join(tmp, 'init.sql')
    with open(init, 'w') as f:
        for i, n in enumerate(nodes): f.write(f"ATTACH 'http://127.0.0.1:{n.port}' AS n{i + 1} (TYPE iceblood);\n")
        f.write("SET scatter_servers = 'n1, n2, n3';\n")
    want = {q: cli(coord_store, q)[1] for q in QUERIES}

    def each(label, exact=False):
        for q in QUERIES: right_or_failed(f'{label} | {q[:60]}', cli(coord_store, q, init), want[q], exact)

    _, plan, _, _ = cli(coord_store, 'EXPLAIN ANALYZE ' + QUERIES[0], init)
    check('the queries scatter over the three nodes', all(f'REMOTE n{i}' in plan for i in (1, 2, 3)), plan[-600:])
    each('healthy', exact=True)

    knobs(nodes[1].store, latency_us=150000, jitter_us=50000)
    each('one node slow', exact=True)
    knobs(nodes[1].store, latency_us=0, jitter_us=0)

    # A node that fails is left out, and the query runs again over the others: the same answer.
    knobs(nodes[1].store, fail_every=3)
    each('one node: every third read 503', exact=True)
    knobs(nodes[1].store, fail_every=1)
    each('one node: every read 503', exact=True)
    knobs(nodes[1].store, fail_every=0)
    each('storage healthy again', exact=True)

    nodes[2].kill()
    each('a node down', exact=True)
    _, plan, _, _ = cli(coord_store, 'EXPLAIN ANALYZE ' + QUERIES[0], init)
    check('a node down: the plan says so, and runs over the others', re.search(r'scatter: n3 (failed|can.t be reached) .* over n1, n2', plan) is not None and 'REMOTE n3' not in plan,
          [l for l in plan.splitlines() if l.startswith('scatter: ')] or plan[-400:])
    nodes[2].start()
    each('the node back', exact=True)

    # A node that goes away while its fragment runs: slow storage keeps the fragment going for a while.
    knobs(nodes[2].store, latency_us=1500000)
    q = QUERIES[0]
    right_or_failed(f'a node killed mid-query | {q[:60]}', during(coord_store, q, init, [nodes[2].store], nodes[2].kill), want[q], exact=True)
    knobs(nodes[2].store, latency_us=0)
    nodes[2].start()
    each('after the kill, the node back', exact=True)

    # A commit while fragments run: they read the snapshot planned before it.
    q = "SELECT count(*), sum(v) FROM s.t"
    before = cli(coord_store, q)[1]
    for n in nodes: knobs(n.store, latency_us=1500000)
    committed = []
    def commit():
        code, _, err, _ = cli(coord_store, "INSERT INTO s.t SELECT i, 'z', 0, 1, 1.0, DATE '2026-01-01' FROM range(900000, 901000) r(i)")
        committed.append((code, err))
    code, rows, err, _ = during(coord_store, q, init, [n.store for n in nodes], commit)
    check('a commit while fragments run goes through', committed[0][0] == 0, committed[0][1])
    for n in nodes: knobs(n.store, latency_us=0)
    check('a commit while fragments run: the answer of the snapshot before it', code == 0 and rows == before, err or f'{rows!r} != {before!r}')
    after = cli(coord_store, q)[1]
    check('after the commit, its rows are in', cli(coord_store, q, init)[1] == after and after != before, after)

    # A commit after the coordinator planned and before any node began: the nodes are frozen while the coordinator plans
    # and sends them their fragments, the commit goes in, and then they go on. Unpinned, they would read the commit. It
    # deletes from files the fragments read: rows it added would be in other files, which fragments don't name.
    before = after
    urllib.request.urlopen(urllib.request.Request(f'http://127.0.0.1:{coord_store}/_sim/reset', method='POST'), timeout=5).read()
    for n in nodes: n.signal(signal.SIGSTOP)
    out = {}
    t = threading.Thread(target=lambda: out.setdefault('r', cli(coord_store, q, init)))
    t.start()
    def planned():
        log = urllib.request.urlopen(f'http://127.0.0.1:{coord_store}/_sim/log', timeout=5).read().decode()
        return '/snap-' in log
    while t.is_alive() and not planned(): time.sleep(0.02)
    time.sleep(1.0)
    check('frozen nodes: the query waits for them', t.is_alive(), out.get('r'))
    code, _, err, _ = cli(coord_store, "DELETE FROM s.t WHERE k % 5 = 1")
    check('a commit between planning and the nodes goes through', code == 0, err)
    for n in nodes: n.signal(signal.SIGCONT)
    t.join()
    code, rows, err, _ = out['r']
    check('a commit between planning and the nodes: the nodes read the snapshot planned', code == 0 and rows == before,
          f'exit {code}: {rows!r} != {before!r} {err[-200:]}')

    # A coordinator that keeps running leaves a node that failed out for a while: only the first query waits for it to give up.
    import pyarrow.ipc as ipc
    port = free_port()
    coord = subprocess.Popen([BIN, 'serve', '--folder', WH, '--listen', f'127.0.0.1:{port}', '--init', init], env=store_env(coord_store),
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    PROCS.append(coord)
    wait_http(f'http://127.0.0.1:{port}/v1/server')
    def ask(sql):
        t = time.time()
        with urllib.request.urlopen(urllib.request.Request(f'http://127.0.0.1:{port}/v1/query', data=sql.encode(), method='POST'), timeout=LIMIT_S) as r:
            return ipc.open_stream(r).read_all().to_pylist(), time.time() - t
    q = QUERIES[0]
    healthy, _ = ask(q)
    knobs(nodes[1].store, fail_every=1)
    first, t1 = ask(q)
    second, t2 = ask(q)
    plan = '\n'.join(str(v) for r in ask('EXPLAIN ANALYZE ' + q)[0] for v in r.values())
    knobs(nodes[1].store, fail_every=0)
    check('a served coordinator, a node failing: the answer, after the node gives up', first == healthy, f'{t1:.1f} s')
    check(f'the next query leaves the node out and waits for nothing ({t1:.1f} s, then {t2:.1f} s)', second == healthy and t2 < 5, f'{t2:.1f} s')
    check('the plan says that it failed a while ago', 'scatter: n2 failed less than 30 s ago' in plan and 'REMOTE n2' not in plan,
          [l for l in plan.splitlines() if l.startswith('scatter: ')] or plan[-400:])
    coord.kill(); coord.wait(timeout=10)

    # Fragments that name the table by the metadata file that the coordinator read, for nodes that allow paths and keep what they
    # cached without asking: the same answers, and after a commit the new file, which nodes that cached the old one read too.
    trust = os.path.join(tmp, 'trust.sql')
    with open(trust, 'w') as f: f.write("SET validate_external_file_cache = 'NO_VALIDATION';\n")
    by_files = os.path.join(tmp, 'by_files.sql')
    with open(by_files, 'w') as f:
        for i, n in enumerate([Node(root, ['--init', trust, '--allow-paths']) for _ in range(3)]):
            f.write(f"ATTACH 'http://127.0.0.1:{n.port}' AS n{i + 1} (TYPE iceblood);\n")
        # No scatter_metadata_files: its default, auto, takes the nodes at their word that they allow paths.
        f.write("SET scatter_servers = 'n1, n2, n3';\n")
    for round in ('before', 'after'):
        for q in QUERIES:
            right_or_failed(f'by metadata files, {round} a commit | {q[:60]}', cli(coord_store, q, by_files), cli(coord_store, q)[1], exact=True)
        _, plan, _, _ = cli(coord_store, 'EXPLAIN ANALYZE ' + QUERIES[0], by_files)
        frags = re.findall(r'REMOTE n\d: (.*)', plan)
        check(f'by metadata files, {round} a commit: fragments name the file, with no snapshot',
              len(frags) >= 3 and all(re.search(r"FROM 's3://[^']*/metadata/[^']*\.metadata\.json' AS", x) and 'AT (VERSION' not in x for x in frags), frags[:1] or plan[-400:])
        if round == 'before':
            _, old, _, _ = cli(coord_store, "SELECT snapshot_id FROM iceberg_snapshots('s.t') ORDER BY sequence_number DESC LIMIT 1")
            old = old.splitlines()[-1]
            code, _, err, _ = cli(coord_store, "INSERT INTO s.t SELECT i, 'y', 2, 5, 2.0, DATE '2026-02-01' FROM range(910000, 912000) r(i)")
            check('by metadata files: the commit goes through', code == 0, err)
    # Off by hand, and for the first nodes, which don't allow paths: the table's name and its snapshot.
    names = os.path.join(tmp, 'names.sql')
    with open(names, 'w') as f: f.write(open(by_files).read() + "SET scatter_metadata_files = false;\n")
    for label, at in (('set off', names), ('nodes that allow no paths', init)):
        _, plan, _, _ = cli(coord_store, 'EXPLAIN ANALYZE ' + QUERIES[0], at)
        frags = re.findall(r'REMOTE n\d: (.*)', plan)
        check(f'by metadata files {label}: fragments name the table at its snapshot', len(frags) >= 3 and all('AT (VERSION' in x and '.metadata.json' not in x for x in frags), frags[:1] or plan[-400:])
    q = f"SELECT count(*), sum(v) FROM s.t AT (VERSION => {old})"
    right_or_failed(f'by metadata files, an older snapshot | {q}', cli(coord_store, q, by_files), cli(coord_store, q)[1], exact=True)
    _, plan, _, _ = cli(coord_store, 'EXPLAIN ANALYZE ' + q, by_files)
    # Its fragments pin that snapshot by the table's name: the newest file has another.
    check('by metadata files, an older snapshot is read by no newest file', '.metadata.json' not in plan, [l for l in plan.splitlines() if 'scatter' in l or 'REMOTE' in l][:3])


TMP = []
try:
    main()
finally:
    for p in PROCS:
        try: os.killpg(p.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError): p.kill()
# A run that passed leaves nothing; one that failed keeps its tables, to look at.
for t in TMP:
    if FAILED == 0: shutil.rmtree(t, ignore_errors=True)
    else: print(f'its tables: {t}')
print('all passed' if FAILED == 0 else f'{FAILED} failed')
sys.exit(1 if FAILED else 0)
