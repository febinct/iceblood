#!/usr/bin/env python3
"""Random queries scattered over three `iceblood serve` nodes, against the same queries on one node, from one seed.

The seed chooses the data (how many files, their sizes, NULLs, deletes, an update) and the queries: aggregates over random
keys, aggregates and predicates; inner and left joins with a small table; `EXISTS`, `IN` and `NOT IN` with and without
NULLs; top-N ordered by a unique key last, so that one answer is right; and shapes the scatter must refuse. Every answer,
or error, must be the single-node one. A failure prints the seed and the query; the same seed gives the same data and
queries again. At the end it says how many queries were scattered, so that a generator that stops reaching the scatter
is seen.

Usage: python3 tests/scatter/fuzz.py /path/to/iceblood [--seed N] [--seeds K] [--queries Q]
"""
import argparse, os, shutil, random, socket, subprocess, sys, tempfile, time, urllib.request

ap = argparse.ArgumentParser()
ap.add_argument('binary')
ap.add_argument('--seed', type=int, default=None, help='the first seed (default: a random one)')
ap.add_argument('--seeds', type=int, default=1, help='how many seeds, from the first one up')
ap.add_argument('--queries', type=int, default=60, help='queries for each seed')
A = ap.parse_args()
BIN = os.path.abspath(A.binary)
NODES = []


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def cli(wh, sql, init=None):
    args = [BIN, '--folder', wh] + (['--init', init] if init else ['--no-init']) + [sql]
    p = subprocess.run(args, capture_output=True, text=True, timeout=180)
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


def data(r: random.Random):
    """Statements that make the tables: s.t of many files, s.dim and s.keys small, all with NULLs."""
    nulls = [r.choice([7, 11, 13, 17, 19]) for _ in range(4)]
    def col(expr, i):
        return f"CASE WHEN i % {nulls[i]} = {r.randrange(nulls[i])} THEN NULL ELSE {expr} END"
    sql = ["CREATE TABLE s.t (k BIGINT, g VARCHAR, h INT, v BIGINT, x DECIMAL(12, 2), d DATE)"]
    start = 0
    for _ in range(r.randint(4, 11)):
        n = r.choice([1, 50, 800, 3000, 9000])
        letter = "['a','b','c','d','e'][1 + i % 5]"
        sql.append(f"INSERT INTO s.t SELECT i, {col(letter, 0)}, {col('(i % 5)::INT', 1)}, "
                   f"{col(f'(i * {r.choice([7, 31, 101])}) % 1000', 2)}, {col('(i % 97) * 1.25', 3)}, DATE '2026-01-01' + (i % 120)::INT "
                   f"FROM range({start}, {start + n}) r(i)")
        start += n
    if r.random() < 0.8: sql.append(f"DELETE FROM s.t WHERE k % {r.choice([5, 23, 37])} = {r.randrange(5)}")
    if r.random() < 0.6: sql.append(f"UPDATE s.t SET v = v + 1 WHERE k % {r.choice([3, 41])} = 0")
    sql += ["CREATE TABLE s.dim (h INT, label VARCHAR, w INT)",
            "INSERT INTO s.dim VALUES " + ', '.join(r.sample(["(0, 'zero', 10)", "(1, 'one', 20)", "(2, 'two', 30)", "(3, 'three', NULL)",
                                                               "(4, 'four', 40)", "(NULL, 'none', 50)"], r.randint(2, 6))),
            "CREATE TABLE s.keys (g VARCHAR)",
            "INSERT INTO s.keys VALUES " + ', '.join(r.sample(["('a')", "('c')", "('e')", "('z')", "(NULL)"], r.randint(1, 4)))]
    return sql, start


class Gen:
    AGGS = ['count(*)', 'count({p}v)', 'count({p}g)', 'sum({p}v)', 'sum({p}x)', 'min({p}v)', 'max({p}v)', 'min({p}d)', 'max({p}d)',
            'min({p}g)', 'max({p}g)', 'avg({p}v)', 'avg({p}x)', 'sum({p}v * 2 + {p}h)', 'avg({p}v + 1)', 'count({p}h)']
    # Kept on one node; the answer must still be right.
    REFUSED = ['count(DISTINCT {p}g)', 'sum({p}v) FILTER (WHERE {p}h = 1)', 'string_agg(DISTINCT {p}g, \',\' ORDER BY {p}g)']

    def __init__(self, r: random.Random, rows: int):
        self.r, self.rows = r, rows

    def atom(self, p):
        r = self.r
        return r.choice([
            f"{p}v > {r.randrange(1000)}", f"{p}v <= {r.randrange(1000)}", f"{p}v IS NULL", f"{p}v IS NOT NULL",
            f"{p}g = '{r.choice('abcdez')}'", f"{p}g IS NULL", f"{p}g IN ('a', '{r.choice('bcde')}')", f"{p}h <> {r.randrange(5)}",
            f"{p}d >= DATE '2026-0{r.randint(1, 4)}-{r.randint(10, 28)}'", f"{p}x BETWEEN {r.randrange(60)} AND {r.randrange(60, 130)}",
            f"{p}k % {r.choice([2, 3, 7])} = {r.randrange(2)}", f"{p}k < {r.randrange(max(self.rows, 1))}"])

    def pred(self, p, depth=0):
        r = self.r
        if depth >= 2 or r.random() < 0.5: return self.atom(p)
        op = r.choice(['AND', 'OR', 'NOT'])
        if op == 'NOT': return f"NOT ({self.pred(p, depth + 1)})"
        return f"({self.pred(p, depth + 1)} {op} {self.pred(p, depth + 1)})"

    def where(self, p, chance=0.6):
        return f" WHERE {self.pred(p)}" if self.r.random() < chance else ''

    def aggs(self, p):
        r = self.r
        out = r.sample(self.AGGS, r.randint(1, 4))
        if r.random() < 0.1: out.append(r.choice(self.REFUSED))
        return [a.format(p=p) for a in out]

    def grouped(self, keys, aggs, src, where, having_on):
        r = self.r
        sel = ', '.join(keys + aggs)
        group = f" GROUP BY {', '.join(keys)}" if keys else ''
        having = f" HAVING {having_on} > {r.randrange(3000)}" if keys and r.random() < 0.25 else ''
        order = f" ORDER BY {', '.join(str(i + 1) for i in range(len(keys) + len(aggs)))}" if keys else ''
        if keys and r.random() < 0.35:
            # The first groups of an order by all the keys, in any order and direction: groups don't tie in it.
            by = r.sample(range(len(keys)), len(keys))
            order = " ORDER BY " + ', '.join(f"{i + 1}{r.choice(['', ' DESC'])}{r.choice(['', ' NULLS FIRST', ' NULLS LAST'])}" for i in by)
            order += f" LIMIT {r.choice([1, 2, 5, 40])}" + (f" OFFSET {r.choice([1, 3])}" if r.random() < 0.3 else '')
        return f"SELECT {sel} FROM {src}{where}{group}{having}{order}"

    def aggregate(self):
        keys = self.r.sample(['g', 'h', 'd'], self.r.choice([0, 1, 1, 2]))
        return self.grouped(keys, self.aggs(''), 's.t', self.where(''), 'count(*)')

    def join(self):
        r = self.r
        kind = r.choice(['JOIN', 'LEFT JOIN'])
        on = 't.h = d.h' + (f" AND d.w > {r.choice([15, 25, 35])}" if r.random() < 0.4 else '')
        keys = r.sample(['d.label', 't.g', 't.h'], r.choice([0, 1, 1, 2]))
        aggs = self.aggs('t.') + (['count(d.w)', 'max(d.label)'][:r.randint(0, 2)])
        return self.grouped(keys, aggs, f"s.t t {kind} s.dim d ON {on}", self.where('t.', 0.4), 'count(*)')

    def semi(self):
        r = self.r
        sub = r.choice([
            f"{r.choice(['', 'NOT '])}EXISTS (SELECT 1 FROM s.dim d WHERE d.h = t.h{r.choice(['', ' AND d.w < 25', ' AND d.w IS NULL'])})",
            f"t.g {r.choice(['', 'NOT '])}IN (SELECT g FROM s.keys{r.choice(['', ' WHERE g IS NOT NULL'])})",
            f"t.h {r.choice(['', 'NOT '])}IN (SELECT h FROM s.dim{r.choice(['', ' WHERE h IS NOT NULL'])})"])
        extra = f" AND {self.pred('t.')}" if r.random() < 0.3 else ''
        keys = r.sample(['t.g', 't.h'], r.choice([0, 1]))
        return self.grouped(keys, self.aggs('t.'), 's.t t', f" WHERE {sub}{extra}", 'count(*)')

    def top(self):
        r = self.r
        by = r.choice(['v', 'x', 'g', 'd', 'h', 'v * 3 - h'])
        cols = ', '.join(['k'] + r.sample(['g', 'h', 'v', 'x', 'd'], r.randint(1, 3)))
        order = f"{by}{r.choice(['', ' DESC'])}{r.choice(['', ' NULLS FIRST', ' NULLS LAST'])}, k{r.choice(['', ' DESC'])}"
        limit = r.choice([1, 3, 10, 50, 400])
        offset = f" OFFSET {r.choice([1, 7, 30])}" if r.random() < 0.3 else ''
        return f"SELECT {cols} FROM s.t{self.where('', 0.5)} ORDER BY {order} LIMIT {limit}{offset}"

    def query(self):
        return self.r.choices([self.aggregate, self.join, self.semi, self.top], weights=[4, 3, 2, 2])[0]()


def run_seed(seed):
    r = random.Random(seed)
    tmp = tempfile.mkdtemp(prefix=f'iceblood-fuzz-{seed}-')
    wh = os.path.join(tmp, 'wh')
    setup, rows = data(r)
    for q in setup:
        code, _, err = cli(wh, q)
        if code: sys.exit(f'seed {seed}: setup failed: {q}: {err}')
    ports = [start_node(wh) for _ in range(3)]
    init = os.path.join(tmp, 'init.sql')
    with open(init, 'w') as f:
        for i, p in enumerate(ports): f.write(f"ATTACH 'http://127.0.0.1:{p}' AS n{i + 1} (TYPE iceblood);\n")
        f.write("SET scatter_servers = 'n1, n2, n3';\n")
    g = Gen(r, rows)
    failed, scattered = 0, 0
    for i in range(A.queries):
        q = g.query()
        one = cli(wh, q)
        many = cli(wh, q, init)
        # Rows when either answers; when both fail, any error will do. The timing either prints differs.
        same = (one[0], one[1]) == (many[0], many[1]) if one[0] == 0 or many[0] == 0 else True
        if not same:
            failed += 1
            print(f'FAIL  seed {seed} query {i}: {q}\n      one node:  {one[0]} {one[1][:400]!r} {one[2][:200]}\n'
                  f'      scattered: {many[0]} {many[1][:400]!r} {many[2][:200]}', flush=True)
        if one[0] == 0 and 'REMOTE n' in cli(wh, 'EXPLAIN ANALYZE ' + q, init)[1]: scattered += 1
    for p in NODES: p.kill()
    for p in NODES: p.wait(timeout=10)
    NODES.clear()
    if scattered < A.queries // 4:
        # Every seed's table has four files or more, and most queries can be scattered: a seed that scatters few has met a
        # rule that keeps whole tables on one node.
        print(f'FAIL  seed {seed}: only {scattered} of {A.queries} queries scattered', flush=True)
        failed += 1
    print(f"{'ok    ' if failed == 0 else 'FAIL  '}seed {seed}: {A.queries} queries over {rows} rows, {scattered} scattered"
          + ('' if failed == 0 else f', {failed} differ; again: python3 tests/scatter/fuzz.py BIN --seed {seed}'), flush=True)
    # A seed that passed leaves nothing; one that failed keeps its tables, to look at.
    if failed == 0: shutil.rmtree(tmp, ignore_errors=True)
    else: print(f'      its tables: {tmp}', flush=True)
    return failed, scattered


first = A.seed if A.seed is not None else random.SystemRandom().randrange(1 << 32)
total_failed, total_scattered = 0, 0
try:
    for s in range(first, first + A.seeds):
        f, sc = run_seed(s)
        total_failed += f
        total_scattered += sc
finally:
    for p in NODES: p.kill()
print('all passed' if total_failed == 0 else f'{total_failed} failed')
sys.exit(1 if total_failed else 0)
