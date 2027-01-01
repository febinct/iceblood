#!/usr/bin/env python3
"""Aggregates scattered over running `iceblood serve` nodes (`SET scatter_servers`), against the same queries on one node.

Three nodes and a coordinator open one folder warehouse. A table of many files, with deletes and an update, is aggregated in
many shapes, each three times so that the nodes reuse what they cached, averages too, and every answer must equal the single-node one. Plans
are checked to have scattered, each file to go to one node, a commit after planning to stay unseen, shapes that can't be
scattered to run as before, and a name that isn't attached to be an error.

Usage: python3 tests/scatter/run.py /path/to/iceblood
"""
import os, re, shutil, socket, subprocess, sys, tempfile, time, urllib.request

if len(sys.argv) < 2: sys.exit('usage: python3 tests/scatter/run.py ICEBLOOD_BINARY')
BIN = os.path.abspath(sys.argv[1])
FAILED = 0
NODES = []


def check(label, ok, detail: object = "") -> None:
    global FAILED
    if not ok: FAILED += 1
    print(f"{'ok    ' if ok else 'FAIL  '}{label}" + ('' if ok else f': {str(detail)[:600]}'), flush=True)


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def cli(wh, sql, init=None):
    args = [BIN, '--folder', wh] + (['--init', init] if init else ['--no-init']) + [sql]
    p = subprocess.run(args, capture_output=True, text=True, timeout=120)
    return p.returncode, '\n'.join(l for l in p.stdout.splitlines() if not l.startswith('time_us=')), p.stderr.strip()


def start_node(wh):
    port = free_port()
    p = subprocess.Popen([BIN, 'serve', '--folder', wh, '--listen', f'127.0.0.1:{port}', '--no-init'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    NODES.append(p)
    for _ in range(100):
        try:
            urllib.request.urlopen(f'http://127.0.0.1:{port}/v1/server', timeout=1).read()
            return port
        except OSError:
            time.sleep(0.1)
    sys.exit(f'node on {port} did not start')


QUERIES = [
    "SELECT g, count(*), sum(v), min(v), max(v) FROM s.t GROUP BY g ORDER BY g",
    "SELECT count(*), sum(v), min(d), max(d) FROM s.t",
    "SELECT count(*) FROM s.t",
    "SELECT g, count(*) FROM s.t WHERE v > 500 GROUP BY g ORDER BY g",
    "SELECT count(*), min(w), max(w) FROM s.t WHERE d >= DATE '2026-03-01'",
    "SELECT g, h, count(*), sum(x) FROM s.t GROUP BY g, h ORDER BY g, h",
    "SELECT count(*) AS n FROM s.t WHERE v BETWEEN 100 AND 200 HAVING count(*) > 0",
    # Averages, as a sum and a count on each node.
    "SELECT g, avg(v) FROM s.t GROUP BY g ORDER BY g",
    "SELECT avg(x), avg(v * 2), count(*) FROM s.t",
    "SELECT g, h, sum(x), avg(x), avg(v), count(*), min(d) FROM s.t WHERE d <= DATE '2026-04-01' GROUP BY g, h ORDER BY g, h",
    "SELECT g, avg(v) AS a FROM s.t GROUP BY g HAVING avg(v) > 490 ORDER BY g",
    # Filters that rule out files by their bounds: only the files left are split, and the answer is the same. See PRUNED.
    "SELECT count(*), sum(v), avg(x) FROM s.t WHERE k >= 22000",
    "SELECT g, count(*) FROM s.t WHERE k < 9000 OR k >= 31000 GROUP BY g ORDER BY g",
    # Joins where each row of the big table makes at most one row: the small side is read whole by every node.
    "SELECT d.label, count(*), sum(t.v), avg(t.x) FROM s.t t JOIN s.dim d ON t.h = d.h GROUP BY d.label ORDER BY d.label",
    "SELECT d.label, count(*), count(d.w) FROM s.t t LEFT JOIN s.dim d ON t.h = d.h AND d.w > 15 GROUP BY d.label ORDER BY d.label",
    "SELECT count(*), sum(v) FROM s.t t WHERE EXISTS (SELECT 1 FROM s.dim d WHERE d.h = t.h AND d.w < 25)",
    "SELECT count(*) FROM s.t t WHERE NOT EXISTS (SELECT 1 FROM s.dim d WHERE d.h = t.h)",
    "SELECT g, count(*) FROM s.t WHERE g IN (SELECT g FROM s.keys) GROUP BY g ORDER BY g",
    "SELECT count(*) FROM s.t WHERE g NOT IN (SELECT g FROM s.keys)",
    "SELECT count(*) FROM s.t WHERE g NOT IN (SELECT g FROM s.keys WHERE g IS NOT NULL)",
    "SELECT d.label, k.g, count(*) FROM s.t t JOIN s.dim d ON t.h = d.h JOIN s.keys k ON t.g = k.g GROUP BY 1, 2 ORDER BY 1, 2",
    # The first groups of an order by all their keys: each node sends only its first groups. See FIRST_GROUPS.
    "SELECT k % 1000 AS b, count(*), sum(v), avg(x) FROM s.t GROUP BY b ORDER BY b LIMIT 7",
    "SELECT g, h, count(*), min(d) FROM s.t GROUP BY g, h ORDER BY h DESC, g LIMIT 5 OFFSET 2",
    "SELECT d.label, t.h, count(*) FROM s.t t LEFT JOIN s.dim d ON t.h = d.h GROUP BY d.label, t.h ORDER BY d.label NULLS FIRST, t.h LIMIT 2",
    # Orders that a server's groups don't settle: by an aggregate, or by some of the keys. The groups are all sent.
    "SELECT k % 1000 AS b, count(*), sum(v) FROM s.t GROUP BY b ORDER BY sum(v) DESC, b LIMIT 4",
    "SELECT g, h, count(*) FROM s.t GROUP BY g, h ORDER BY g, count(*) DESC, h LIMIT 3",
    # Top-N: each node's first rows of its slice, in order again. Orders without ties, so that one answer is right.
    "SELECT g, v FROM s.t ORDER BY v DESC, k LIMIT 5",
    "SELECT k, g FROM s.t ORDER BY k LIMIT 10 OFFSET 7",
    "SELECT k, v, x FROM s.t WHERE h = 2 ORDER BY x DESC, k DESC LIMIT 12",
    "SELECT t.k, d.label FROM s.t t JOIN s.dim d ON t.h = d.h WHERE d.w > 15 ORDER BY t.v, t.k LIMIT 8",
    "SELECT k FROM s.t WHERE g = 'a' ORDER BY k DESC LIMIT 9500",
]
# Queries of QUERIES whose fragments each send their first groups only, with a LIMIT of that many.
FIRST_GROUPS = {
    "SELECT k % 1000 AS b, count(*), sum(v), avg(x) FROM s.t GROUP BY b ORDER BY b LIMIT 7": 7,
    "SELECT g, h, count(*), min(d) FROM s.t GROUP BY g, h ORDER BY h DESC, g LIMIT 5 OFFSET 2": 7,
    "SELECT d.label, t.h, count(*) FROM s.t t LEFT JOIN s.dim d ON t.h = d.h GROUP BY d.label, t.h ORDER BY d.label NULLS FIRST, t.h LIMIT 2": 2,
}
# Queries of QUERIES whose filters rule out files of s.t by their bounds, with those filters: their fragments must name every
# file that holds a row the filter wants, and fewer than all.
PRUNED = {
    "SELECT count(*), sum(v), avg(x) FROM s.t WHERE k >= 22000": "k >= 22000",
    "SELECT g, count(*) FROM s.t WHERE k < 9000 OR k >= 31000 GROUP BY g ORDER BY g": "k < 9000 OR k >= 31000",
}
# Not scattered: no exact partial result, or no aggregate right over the scan. They must still be right.
# Shapes that stay on one node, each with the reason `EXPLAIN ANALYZE` must give.
LOCAL = [
    ("SELECT count(DISTINCT g) FROM s.t", "a DISTINCT aggregate"),
    ("SELECT avg(DISTINCT v) FROM s.t", "a DISTINCT aggregate"),
    ("SELECT g, count(*) FROM s.t GROUP BY ROLLUP (g) ORDER BY g", "grouping sets"),
    ("SELECT a.g, count(*) FROM s.t a JOIN s.t b ON a.k = b.k GROUP BY a.g ORDER BY a.g", "each table it reads may give a row more than once"),
    # A top-N of more rows than a node sends.
    ("SELECT k FROM s.t ORDER BY k LIMIT 20000", "LIMIT and OFFSET of 20000 rows, over the 10000"),
    # The big table on a side whose rows a join doesn't keep alone, inside a subquery that is checked, or read twice: the
    # small table is the one left to split, and it has one file.
    ("SELECT d.label, count(t.k) FROM s.dim d LEFT JOIN s.t t ON t.h = d.h GROUP BY d.label ORDER BY d.label", "s.dim, the table to split, has 1 data file that its filters may read"),
    # count(*) counts the small side's unmatched rows, which every node would add again if this were scattered.
    ("SELECT d.label, count(*) FROM s.dim d LEFT JOIN s.t t ON t.h = d.h GROUP BY d.label ORDER BY d.label", "s.dim, the table to split, has 1 data file that its filters may read"),
    ("SELECT count(*) FROM s.t t FULL JOIN s.dim d ON t.h = d.h", "each table it reads may give a row more than once"),
    ("SELECT count(*) FROM s.dim d WHERE EXISTS (SELECT 1 FROM s.t t WHERE t.h = d.h)", "s.dim, the table to split, has 1 data file that its filters may read"),
    ("SELECT count(*) FROM s.dim d WHERE d.h NOT IN (SELECT h FROM s.t)", "s.dim, the table to split, has 1 data file that its filters may read"),
    ("SELECT sum(v) FROM s.wide", "a sum of decimals of 30 digits"),
    # Filters that no file's bounds allow: there is nothing to split, and the node answers from no files.
    ("SELECT sum(v) FROM s.t WHERE g = 'none'", "s.t, the table to split, has 0 data files that its filters may read"),
    ("SELECT avg(x) FROM s.t WHERE g = 'none'", "s.t, the table to split, has 0 data files that its filters may read"),
]


def main():
    tmp = tempfile.mkdtemp(prefix='iceblood-scatter-')
    TMP.append(tmp)
    wh = os.path.join(tmp, 'wh')
    setup = ["CREATE SCHEMA s",
             "CREATE TABLE s.t (k BIGINT, g VARCHAR, h INT, v BIGINT, x DECIMAL(12, 2), d DATE, w VARCHAR)"]
    for b in range(9):
        setup.append(f"INSERT INTO s.t SELECT i, ['a','b','c','d'][1 + i % 4], (i % 3)::INT, (i * 7) % 1000, (i % 97) * 1.25, DATE '2026-01-01' + (i % 120)::INT, 'w' || (i % 50) FROM range({b * 4000}, {(b + 1) * 4000}) r(i)")
    setup += ["DELETE FROM s.t WHERE k % 37 = 0", "UPDATE s.t SET v = v + 1 WHERE k % 41 = 0",
              # A small side for joins, read whole by every node; its NULL key matters to NOT IN.
              "CREATE TABLE s.dim (h INT, label VARCHAR, w INT)",
              "INSERT INTO s.dim VALUES (0, 'zero', 10), (1, 'one', 20), (5, 'five', 30), (NULL, 'none', 40)",
              "CREATE TABLE s.keys (g VARCHAR)", "INSERT INTO s.keys VALUES ('a'), ('c'), (NULL)",
              # One large file and eight small ones, to be split by bytes, not by count.
              # Hashes don't compress, so the first file is larger than all the others together.
              "CREATE TABLE s.wide (v DECIMAL(30, 2))", "INSERT INTO s.wide VALUES (1.5)", "INSERT INTO s.wide VALUES (2.5)",
              "CREATE TABLE s.many (k BIGINT, v BIGINT) PARTITIONED BY (k)", "INSERT INTO s.many SELECT i, i * 3 FROM range(24000) r(i)",
              "CREATE TABLE s.skew AS SELECT i AS k, 'p' || (i % 7) AS g, i * 3 AS v, md5(i::VARCHAR) AS m FROM range(60000) r(i)"]
    for b in range(8): setup.append(f"INSERT INTO s.skew SELECT i, 'p' || (i % 7), i * 3, md5(i::VARCHAR) FROM range({100000 + b * 50}, {100000 + (b + 1) * 50}) r(i)")
    for q in setup:
        code, _, err = cli(wh, q)
        if code: sys.exit(f'setup failed: {q}: {err}')
    ports = [start_node(wh) for _ in range(3)]
    init = os.path.join(tmp, 'init.sql')
    with open(init, 'w') as f:
        for i, p in enumerate(ports): f.write(f"ATTACH 'http://127.0.0.1:{p}' AS n{i + 1} (TYPE iceblood);\n")
        f.write("SET scatter_servers = 'n1, n2, n3';\n")
    _, files, _ = cli(wh, "SELECT count(DISTINCT filename) FROM s.t")
    check('the table has many data files', int(files.splitlines()[1]) >= 9, files)

    # Answers, three times over the same nodes.
    for q in QUERIES + [q for q, _ in LOCAL]:
        _, want, _ = cli(wh, q)
        for r in range(3):
            code, got, err = cli(wh, q, init)
            if code or got != want:
                check(f'scattered answer equals one node [{r}]: {q}', False, err or f'{got!r} != {want!r}'); break
        else: check(f'scattered answer equals one node x3: {q}', True)

    # The plans: each scattered query has a fragment for every node, and each file is in one fragment.
    for q in QUERIES:
        _, plan, err = cli(wh, 'EXPLAIN ANALYZE ' + q, init)
        frags = re.findall(r'REMOTE (n\d): (.*)', plan)
        named = [f for _, sql in frags for f in re.findall(r"'([^']*\.parquet)'", sql)]
        check(f'scattered over the three nodes: {q}', sorted(n for n, _ in frags) == ['n1', 'n2', 'n3'], plan[-800:] or err)
        limited = [re.search(r'LIMIT (\d+)\s*$', sql) for _, sql in frags]
        if q in FIRST_GROUPS:
            check(f'each node sends its first {FIRST_GROUPS[q]} groups: {q}', all(m and int(m.group(1)) == FIRST_GROUPS[q] for m in limited), [sql[-120:] for _, sql in frags])
        elif 'GROUP BY' in q and 'LIMIT' in q:
            check(f'each node sends all its groups: {q}', not any(limited), [sql[-120:] for _, sql in frags])
        if q in PRUNED:
            holding = {l for l in cli(wh, f"SELECT DISTINCT filename FROM s.t WHERE {PRUNED[q]}")[1].splitlines() if l.endswith('.parquet')}
            every = {l for l in cli(wh, "SELECT DISTINCT filename FROM s.t")[1].splitlines() if l.endswith('.parquet')}
            check(f'each file goes to one node, those the filter may read: {q}', len(named) == len(set(named)) and holding <= set(named) < every,
                  (sorted(holding - set(named)), len(named), len(every)))
        else:
            check(f'each file goes to one node: {q}', len(named) == len(set(named)) and len(named) >= 9, named)
        check(f'every fragment pins one snapshot: {q}', len({re.search(r'AT \(VERSION => (\d+)\)', s).group(1) for _, s in frags if 'AT (VERSION' in s}) == 1 and all('AT (VERSION' in s for _, s in frags), frags)
    for q, why in LOCAL:
        _, plan, _ = cli(wh, 'EXPLAIN ANALYZE ' + q, init)
        check(f'not scattered: {q}', 'REMOTE n' not in plan, plan[-400:])
        notes = [l for l in plan.splitlines() if l.startswith('scatter: ')]
        check(f'says why: {why}', any(why in l for l in notes), notes or plan[:400])

    # A table of more files than one fragment names: each node gets its share as several fragments, and the answer is the
    # same. Its 24,000 names come to about 1.5 MB a node, more than a fragment's SQL may have.
    for q in ["SELECT count(*), sum(v), min(k), max(k) FROM s.many WHERE v % 7 = 1",
              "SELECT k, v FROM s.many WHERE k % 5 = 2 ORDER BY v DESC, k LIMIT 4"]:
        _, want, _ = cli(wh, q)
        code, got, err = cli(wh, q, init)
        check(f'many files, the single-node answer: {q}', code == 0 and got == want, err or f'{got!r} != {want!r}')
        _, plan, _ = cli(wh, 'EXPLAIN ANALYZE ' + q, init)
        frags = re.findall(r'REMOTE (n\d)', plan)
        check(f'many files, more fragments than nodes, on every node: {q}', len(frags) > 3 and set(frags) == {'n1', 'n2', 'n3'}, frags or plan[-400:])

    # Files split by their bytes: the large one alone on a node, and no node with more than an even share and one file.
    q = "SELECT g, count(*), sum(v), max(m) FROM s.skew GROUP BY g ORDER BY g"
    _, want, _ = cli(wh, q)
    code, got, err = cli(wh, q, init)
    _, plan, _ = cli(wh, 'EXPLAIN ANALYZE ' + q, init)
    loads = [[os.path.getsize(f) for f in re.findall(r"'([^']*\.parquet)'", sql)] for _, sql in re.findall(r'REMOTE (n\d): (.*)', plan)]
    sizes = [x for l in loads for x in l]
    big = max(sizes) if sizes else 0
    check('a skewed table scatters and is right', code == 0 and got == want and len(loads) == 3, err or f'{got!r} != {want!r}')
    check('the largest file is alone on its node', [len(l) for l in loads if big in l] == [1], loads)
    check('no node reads more than an even share and one file', max(sum(l) for l in loads) <= sum(sizes) / 3 + big, loads)

    # Names the query leaves unqualified after USE: the nodes have no USE of this session, so fragments name tables in full.
    for q in ["USE s; SELECT g, count(*), avg(v) FROM t GROUP BY g ORDER BY g", "USE s; SELECT count(*), sum(x) FROM t WHERE h = 1"]:
        _, want, _ = cli(wh, q)
        code, got, err = cli(wh, q, init)
        _, plan, _ = cli(wh, q.replace('USE s; ', 'USE s; EXPLAIN ANALYZE '), init)
        check(f'after USE, a table named alone is scattered and right: {q}', code == 0 and got == want and 'REMOTE n1' in plan and '"s"."t"' in plan, err or f'{got!r} != {want!r}')

    # A name that isn't attached is an error, not a quiet run on one node.
    bad = os.path.join(tmp, 'bad.sql')
    with open(bad, 'w') as f: f.write(open(init).read().replace("'n1, n2, n3'", "'n1, n9'"))
    code, _, err = cli(wh, QUERIES[2], bad)
    check('an unattached name in scatter_servers is an error', code != 0 and 'n9' in err, err)

    # The snapshot is the coordinator's: rows committed while nodes run don't count. Run the coordinator with a statement that
    # commits between planning (snapshot fixed) and the nodes reading, by committing from another process first and pinning.
    _, before, _ = cli(wh, "SELECT snapshot_id FROM iceberg_snapshots('s.t') ORDER BY sequence_number DESC LIMIT 1")
    snap = before.splitlines()[1]
    _, want, _ = cli(wh, f"SELECT count(*), sum(v) FROM s.t AT (VERSION => {snap})")
    cli(wh, "INSERT INTO s.t SELECT i, 'z', 0, 1, 1.0, DATE '2026-01-01', 'z' FROM range(36000, 36500) r(i)")
    code, got, err = cli(wh, f"SELECT count(*), sum(v) FROM s.t AT (VERSION => {snap})", init)
    check('a pinned snapshot scatters to that snapshot, not the newest', code == 0 and got == want, err or f'{got!r} != {want!r}')
    # A snapshot before the newest, which the query names itself: scattered, each fragment at it, by the table's own name.
    for q in [f"SELECT count(*), sum(v) FROM s.t AT (VERSION => {snap})",
              f"SELECT d.label, count(*), sum(t.v) FROM s.t AT (VERSION => {snap}) t JOIN s.dim d ON t.h = d.h GROUP BY d.label ORDER BY d.label",
              f"SELECT 'now', count(*), sum(v) FROM s.t WHERE h = 1 UNION ALL SELECT 'then', count(*), sum(v) FROM s.t AT (VERSION => {snap}) WHERE h = 1 ORDER BY 1"]:
        _, want, _ = cli(wh, q)
        code, got, err = cli(wh, q, init)
        _, plan, _ = cli(wh, 'EXPLAIN ANALYZE ' + q, init)
        frags = [sql for _, sql in re.findall(r'REMOTE (n\d): (.*)', plan)]
        check(f'an older snapshot, the single-node answer: {q}', code == 0 and got == want, err or f'{got!r} != {want!r}')
        check(f'an older snapshot is scattered, pinned to it: {q}', len(frags) >= 3 and any(f'"s"."t" AS "q0" AT (VERSION => {snap})' in x for x in frags) and not any('\\0past' in x or 'past' in x.split('FROM')[1][:20] for x in frags),
              frags[:1] or [l for l in plan.splitlines() if l.startswith('scatter: ')] or plan[-400:])
    _, now_want, _ = cli(wh, "SELECT count(*), sum(v) FROM s.t")
    _, now_got, _ = cli(wh, "SELECT count(*), sum(v) FROM s.t", init)
    check('after the commit, the newest snapshot scatters too', now_got == now_want, f'{now_got!r} != {now_want!r}')


TMP = []
try:
    main()
finally:
    for p in NODES: p.terminate()
    for p in NODES: p.wait(timeout=10)
# A run that passed leaves nothing; one that failed keeps its tables, to look at.
for t in TMP:
    if FAILED == 0: shutil.rmtree(t, ignore_errors=True)
    else: print(f'its tables: {t}')
print('all passed' if FAILED == 0 else f'{FAILED} failed')
sys.exit(1 if FAILED else 0)
