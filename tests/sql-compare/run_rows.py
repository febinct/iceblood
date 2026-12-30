# Rows that repeat the one before in all columns read, over all types, for aggregates that ignore repeats (DISTINCT, MIN, MAX, bits, none) and ones
# beside them that don't, with filters on read and unread columns, joins, HAVING, top-N, windows above, CTEs read twice and deleted rows, against DuckDB.
# Usage: run_rows.py BIN SEED N
import csv, io, os, random, re, subprocess, sys, tempfile, duckdb, pyarrow.parquet as pq
B, seed, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3]); r = random.Random(seed); C = r.choice
c = duckdb.connect(); T = tempfile.TemporaryDirectory(prefix='run-rows-'); d = T.name; os.mkdir(d + '/lake')
TY = {'TINYINT': 'x % 120 - 60', 'SMALLINT': 'x % 30000', 'INTEGER': 'x * 7 - 90', 'BIGINT': 'x * 1000000007 - 5', 'UBIGINT': 'x + 18446744073709000000', 'DECIMAL(9,2)': 'x / 4', 'DECIMAL(30,4)': 'x::decimal(30,4) * 10000000000000000',
      'DOUBLE': "case x % 9 when 0 then 0.0 when 1 then '-0.0'::double when 2 then 'nan'::double else x / 8 end", 'FLOAT': 'x / 4', 'BOOLEAN': 'x % 2 = 0', 'DATE': "date '2020-01-01' + (x % 9000)::int", 'TIMESTAMP': "timestamp '2020-01-01' + to_seconds(x * 61)", 'TIME': "time '00:00:00' + to_seconds(x % 86000)",
      'VARCHAR': "case x % 11 when 0 then '' when 1 then 'é' else 'v' || x || repeat('y', (x % 40)::int) end", 'UUID': "(lpad(to_hex(x), 8, '0') || '-0000-4000-8000-000000000001')::uuid"}
NUM = ('TINYINT', 'SMALLINT', 'INTEGER', 'BIGINT'); tabs = []
for t in range(5):
    n = C([100, 5000, 40000, 200000]); ks = [r.choice(list(TY)) for _ in range(5)]; e = []
    for j, k in enumerate(ks):
        m = C([1, 2, 5, 30, 300, 5000, 100000]); run = C([1, 2, 3, 8, 64, 100, 2048, 2049, 5000]); x = C([f'(i // {run}) % {m}', f'(i // {run}) * 7919 % {m}', f'(hash(i // {run}) >> 3)::bigint % {m}', f'case when i % {C([10, 1000])} = 0 then i % {m} else (i // {run}) % {m} end'])
        v = '(' + re.sub(r'\bx\b', lambda _: '(' + x + ')', TY[k]) + ')::' + k
        if r.random() < .5: v = f'case when (i // {C([1, run, 100])}) % {C([2, 7, 50])} = 0 then null else {v} end'
        e.append(f'{v} c{j}')
    c.execute(f"create table t{t} as select {', '.join(e)}, i id from range({n}) t(i)"); os.mkdir(f'{d}/t{t}'); F = C([1, 1, 3])
    for f in range(F):
        s = f'select * from t{t} where id >= {n * f // F} and id < {n * (f + 1) // F} order by id'
        c.execute(f"copy ({s}) to '{d}/t{t}/{f}.parquet' (row_group_size {C([2048, 10240, 61440, 200000])}, parquet_version {C(['v1', 'v2'])}{C(['', '', ', dictionary_size_limit 1000000', ', dictionary_size_limit 5'])})")
    if t == 4:
        name = 'default.t4'; p = subprocess.run([B, '--no-init', '--folder', d + '/lake', f"create table default.t4 as select * from '{d}/t4/*.parquet'; delete from default.t4 where id % {C([3, 97, 1000])} = 1 or id between 300 and {C([310, 4000])}"], capture_output=True, text=True); assert p.returncode == 0, p.stderr
        w = p.args[-1].split(' where ')[1]; c.execute(f'delete from t4 where {w}')
    tabs.append((f't{t}', ks))
def lit(t, j): return '(select ' + f"c{j} from {{{t}}} where c{j} is not null order by c{j} limit 1 offset {C([0, 1, 7, 60])})"
lits = {}
def value(t, j, k):
    if (t, j) not in lits: lits[t, j] = [x for x, in c.execute(f'select distinct c{j}::varchar from (select c{j} from {t} where c{j} is not null limit 5000) limit 40').fetchall()] or ['1']
    v = C(sorted(lits[t, j])).replace("'", "''").replace('{', '{{'); return f"'{v}'::{k}"
def pred(t, ks):
    j = r.randrange(6)
    if j == 5: return f'id {C(["<", ">=", "<>"])} {C([50, 2048, 3000, 20000])}'
    x, k = f'c{j}', ks[j]; v = lambda: value(t, j, k)
    return C([f'{x} = {v()}', f'{x} <> {v()}', f'{x} > {v()}', f'{x} <= {v()}', f'{x} is null', f'{x} is not null', f'{x} in ({v()}, {v()}, {v()})', f'{x} between {v()} and {v()}', f'{x} is distinct from {v()}', f'({x} = {v()} or {x} is null)', f'coalesce({x}, {v()}) <> {v()}', f'id % {C([2, 3, 50])} = 0'])
def aggs(ks):
    j = r.randrange(5); x, k = f'c{j}', ks[j]; f = C(['', '', '', f' filter (where c{r.randrange(5)} is not null)'])
    A = [f'count(distinct {x})' + f] * 4 + [f'min({x})', f'max({x})'] + ([f'sum(distinct {x})' + f, f'bit_and({x})', f'bit_or({x})'] if k in NUM else []) + ([f'min(length({x}))', f"count(distinct {x} || 'a')"] if k == 'VARCHAR' else [])
    if r.random() < .12: A = ['count(*)', f'count({x})', f'bool_or({x} is null)', f'count(distinct ({x}, c{r.randrange(5)}))']
    return C(A)
def grouped(tab=None):
    t, ks = tab or C(tabs); g = r.sample(range(5), C([0, 1, 1, 1, 2, 2, 3])); a = [aggs(ks) for _ in range(C([0, 1, 1, 2, 3]) if g else C([1, 1, 2, 3]))]; w = [pred(t, ks) for _ in range(C([0, 0, 1, 1, 2]))]
    s = [f'c{j} g{i}' for i, j in enumerate(g)] + [f'{x} a{i}' for i, x in enumerate(a)]; w = ' where ' + ' and '.join(w) if w else ''
    h = C(['', '', '', f' having count(distinct c{r.randrange(5)}) > 1', ' having count(*) > 3']) if g else ''
    return f"select {', '.join(s)} from {{{t}}}{w}" + (f" group by {', '.join('c%d' % j for j in g)}" if g else '') + h, len(g), len(a)
def query():
    K = r.random(); q, g, a = grouped()
    if K < .6: return q
    if K < .68: t, ks = C(tabs); g = r.sample(range(5), C([1, 2, 3])); return f"select distinct {', '.join('c%d' % j for j in g)} from {{{t}}}" + C(['', f' where {pred(t, ks)}'])
    if K < .76: cols = [f'g{i}' for i in range(g)] + [f'a{i}' for i in range(a)]; return f"select * from ({q}) order by {', '.join(x + '::varchar desc nulls last' for x in cols)} limit {C([1, 5, 40])}"
    if K < .84: t, ks = C(tabs); j = r.randrange(5); return f'select a.c{j}, count(distinct b.id), min(b.c{(j + 1) % 5}) from {{{t}}} a join {{{t}}} b on a.id = b.id where a.{pred(t, ks) if False else f"c{j} is not null"} group by 1'
    if K < .90: q2, _, _ = grouped(); return f'with w as ({q}) select count(*) n, (select count(*) from w) m, (select count(*) from ({q2})) k from w'
    if K < .95: t, ks = C(tabs); j, i = r.sample(range(5), 2); return f'select c{j}, n, max(n) over () from (select c{j}, count(distinct c{i}) n from {{{t}}} group by 1)'
    t, ks = C(tabs); j, i, k = r.sample(range(5), 3); return f'select c{j}, c{i}, count(distinct c{k}), max(c{k}) from {{{t}}} group by {C(["rollup", "cube"])}(c{j}, c{i})'
def norm(v):
    if v is None: return 'NULL'
    v = str(v); l = v.lower()
    if l in ('nan', 'inf', '-inf'): return l
    if '.' in v and ':' not in v or 'e' in l[1:]:
        try: f = float(v); return '%.7g' % (f if f else 0.0)
        except ValueError: pass
    return v
def run(qs, opts):
    p = subprocess.run([B, '--no-init', '--folder', d + '/lake', *opts, ''.join(q + ";select '#####' as mark;" for q in qs)], capture_output=True, text=True, timeout=100); out, cur = [], []
    for row in csv.reader(io.StringIO(p.stdout)):
        if row == ['mark']: continue
        if row == ['#####']: out.append(sorted(tuple(map(norm, x)) for x in cur[1:])); cur = []
        else: cur.append(row or [''])
    return out, p.stderr[-300:]
bad = ref = full = skip = done = 0; ours = {t: f"'{d}/{t}/*.parquet'" for t, _ in tabs}; ours['t4'] = 'default.t4'; same = {t: t for t in ours}
while done < N:
    qs, want = [], []
    while len(qs) < 25 and done < N:
        done += 1; q = query()
        try: rows = c.execute('select columns(*)::varchar from (' + q.format(**same) + ')').fetchall()
        except duckdb.Error as e: skip += 1; continue
        if len(rows) > 30000: continue
        qs.append(q.format(**ours)); want.append(sorted(tuple(map(norm, x)) for x in rows)); full += len(rows) > 1
    opts = C([[], [], ['--workers', '1'], ['--workers', '7'], ['--memory', '60']]); got, err = run(qs, opts)
    if len(got) < len(qs): got = []
    for i, q in enumerate(qs):
        g = got[i] if got else (run([q], opts)[0] or [None])[0]
        if g is None: ref += 1; print('REFUSED', opts, q.replace(d, ''), run([q], opts)[1][-250:], flush=True)
        elif g != want[i]: bad += 1; print('BAD', opts, q.replace(d, ''), [x for x in g if x not in want[i]][:3], [x for x in want[i] if x not in g][:3], len(g), len(want[i]), flush=True)
print(f'{seed}: {N} queries, {bad} bad, {ref} refused, {full} with several rows, {skip} refused by DuckDB')
