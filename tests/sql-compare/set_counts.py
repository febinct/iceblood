# set_counts.py BIN SEED N: INTERSECT ALL and EXCEPT ALL, also nested, filtered, joined, limited and with sides of very different sizes, over
# numbers, texts, dates, floating point numbers, lists and nulls, and with columns of different types. Against DuckDB. Which of -0.0 and 0.0,
# equal rows, stands for both is up to the engine, so nothing here compares their texts.
import csv, io, os, random, subprocess, sys, tempfile
import duckdb

BIN, seed, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
R = random.Random(seed); C = R.choice; T = tempfile.mkdtemp(prefix='iceblood-set-counts-'); db = duckdb.connect(); db.execute('SET threads = 1')
for k, n in enumerate([0, 50, 3_000, 60_000, 90_000]):
    db.execute(f"""COPY (SELECT n i, CASE WHEN n % 11 <> 3 THEN (hash(n, {k}) % {n // 3 + 1})::INTEGER END a, (hash(n, 1, {k}) % 40)::BIGINT b, CASE WHEN n % 7 <> 3 THEN 'text number ' || hash(n, 2, {k}) % 300 END t, 'u' || hash(n, 3, {k}) % {n + 1} u,
        DATE '2026-01-01' + (hash(n, 4, {k}) % 200)::INTEGER d, CASE hash(n, 5, {k}) % 6 WHEN 0 THEN 'NaN' WHEN 1 THEN NULL WHEN 2 THEN '-0.0' WHEN 3 THEN '0' ELSE '2.5' END::DOUBLE x, ((hash(n, 6, {k}) % 900)::INTEGER / 4)::DECIMAL(9, 2) m, [hash(n, 7, {k}) % 3, 5] l
        FROM range({n}) r(n)) TO '{T}/t{k}.parquet'""")
WIDE = {'a': 'a::BIGINT', 'b': 'b::HUGEINT', 'm': 'm::DECIMAL(18, 4)', 'd': 'd::TIMESTAMP'}
def part(cols, other):
    read = ', '.join(WIDE.get(c, c) if other and R.random() < .3 else c for c in cols)
    k = C([0, 1, 2, 3, 3, 4, 4, 4]); where = C(['', '', '', ' WHERE i % 3 = 1', ' WHERE m > 100', ' WHERE b = 7', ' WHERE i < 5'])
    return f"SELECT {C(['', '', '', 'DISTINCT '])}{read} FROM '{T}/t{k}.parquet'{where}"
def query():
    cols = C([['a'], ['b'], ['a', 'b'], ['t'], ['u'], ['t', 'b'], ['d', 'x'], ['x'], ['m', 'd'], ['b', 'l'], ['a', 't', 'd'], ['b', 'b'], ['a', 'u']]); names = [f'c{i}' for i in range(len(cols))]
    q = part(cols, False)
    for _ in range(C([1, 1, 1, 2])): q = f'({q}) {C(["EXCEPT ALL", "INTERSECT ALL"])} ({part(cols, True)})'
    s = f'({q}) s({", ".join(names)})'; c = C(names); p = R.random()
    if p < .3: return f'SELECT * FROM {s}'
    if p < .5: return f'SELECT count(*), count(c0), min(c0), max({c}) FROM {s}'
    if p < .65: return f'SELECT {c}, count(*) FROM {s} GROUP BY 1'
    if p < .8: return f'SELECT * FROM {s} WHERE {C([f"{c} IS NULL", f"{c} IS NOT NULL", f"{c}::VARCHAR > $$2$$"])}'
    if p < .9: return f"SELECT s.*, t.i FROM {s} JOIN '{T}/t1.parquet' t ON c0 = t.{cols[0]}"
    return f'SELECT {c} FROM {s} ORDER BY {c} NULLS LAST LIMIT {C([1, 100, 5000])}'
bad = refused = 0
for _ in range(N):
    q = f'SELECT COLUMNS(*)::VARCHAR FROM ({query()}) z'
    try: want = sorted(['NULL' if v is None else v.replace('-0.0', '0.0') for v in r] for r in db.execute(q).fetchall())
    except duckdb.Error as e: refused += 1; print('refused', str(e)[:200], q.replace(T, 'T')) if '-v' in sys.argv else None; continue
    p = subprocess.run([BIN, '--workers', C('14'), q], capture_output=True, text=True, timeout=300)
    got = sorted([v.replace('-0.0', '0.0') for v in g] or [''] for g in list(csv.reader(io.StringIO(p.stdout)))[1:] if not (g and g[0].startswith('time_us=')))
    if p.returncode or got != want:
        bad += 1; print('BAD', q.replace(T, 'T'), p.stderr[:300], [x for x in zip(got, want) if x[0] != x[1]][:2], len(got), len(want))
print(f'{seed}: {N} queries, {bad} bad, {refused} refused by DuckDB')
sys.exit(bad > 0)
