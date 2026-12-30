# repeated_args.py BIN SEED N [WORKERS]: functions, casts, lambdas and structs of values that repeat from row to row, as UNNEST and
# joins leave them, against DuckDB: lists, texts, structs and numbers with nulls, stretches of 1 to 5,000 rows, filters before and
# after, results that are grouped, sorted, counted or listed. For pkg/exec/repeated.blood. Needs duckdb.
import csv, io, os, random, subprocess, sys, tempfile
import duckdb

BIN, seed, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
WORKERS = sys.argv[4] if len(sys.argv) > 4 else None
R = random.Random(seed)
D = tempfile.mkdtemp(prefix='iceblood-repeated-')
pick, chance = R.choice, lambda p: R.random() < p


def rows(n, longest):
    out = []
    for i in range(n):
        k = pick([0, 1, 2, 5, longest // 7, longest]) if chance(.8) else R.randint(0, longest)
        xs = None if chance(.06) else [None if chance(.05) else R.randint(-9, 60) for _ in range(k)]
        ts = None if chance(.06) else [None if chance(.05) else pick(['', 'a', 'Bc', 'dé', 'x y', '12', '-7', "q'q", 'long text of more than twelve']) for _ in range(R.randint(0, 6))]
        out.append((i, R.randint(0, 5), xs, ts, None if chance(.1) else pick(['', 'abc', 'A,b,,c', '17', 'Zoë', 'a longer text, with commas, in it']), None if chance(.1) else R.randint(-3, 9)))
    return out


def lit(v):
    if v is None: return 'null'
    if isinstance(v, list): return '[' + ', '.join(map(lit, v)) + ']'
    return "'" + v.replace("'", "''") + "'" if isinstance(v, str) else str(v)


con = duckdb.connect()
con.execute('set threads = 1')
con.execute('create table t(id int, g int, xs int[], ts varchar[], s varchar, k int)')
con.executemany('insert into t values (?, ?, ?, ?, ?, ?)', rows(40, pick([300, 2000, 5000])))
con.execute("create table u as select (i % 40)::int id, (i * 7 % 13)::int w from range(600) r(i)")
for t in 'tu': con.execute(f"copy (from {t} order by all) to '{D}/{t}.parquet'")

LISTS = ['xs', 'ts', 'list_sort(xs)', 'list_sort(list_distinct(ts))', 'xs[2:k]', 'list_concat(xs, xs)', "string_split(s, ',')", 'list_transform(xs, lambda x: x + k)', 'list_transform(ts, lambda x, i: x || i::varchar)',
         'list_filter(xs, lambda x: x > k)', "list_filter(ts, lambda x: x <> s)", '[k, g]', 'list_reverse(xs)', 'list_transform(xs, lambda x: x + v)', 'list_transform(xs[1:3], lambda x: list_sum(list_transform(xs[1:5], lambda y: y * x + k)))']
TEXTS = ['s', 'upper(s)', 's || k::varchar', "array_to_string(ts, '-')", "replace(s, 'a', ts[1])", 'substring(s, k, 3)', "{'a': xs, 'b': k}::varchar", "{'a': s}::varchar", 'ts[2]', "concat_ws('/', s, k, ts[1])", 'md5(s)', "regexp_replace(s, '[a-c]', 'z')", "case when k > 2 then s else ts[1] end",
         'to_json(ts)::varchar', "json_extract_string(to_json(ts), '$[1]')", 'lpad(s, 9, ts[1])', 'chr(k + 70)', 'reverse(s)']
NUMBERS = ['k', 'length(s)', 'list_sum(xs)', 'list_max(xs)', 'len(xs)', 'list_position(xs, k)', 'list_contains(xs, k)::int', 'list_contains(xs, v::int)::int', 'try_cast(s as int)', 'try_cast(ts[1] as int)', 'strpos(s, ts[1])', 'list_unique(xs)', 'len(list_filter(xs, lambda x: x = v))',
           'list_reduce(xs[1:9], lambda a, b: a + b * k, 0)', "list_aggregate(xs, 'min')", 'levenshtein(s, ts[1])', '(s like ts[1] || \'%\')::int', 'quantile_cont(k, .5) over (partition by id)']


def value(plain=False):
    kind = pick('ltnn' if not plain else 'tn')
    e = pick({'l': LISTS, 't': TEXTS, 'n': NUMBERS[:-1]}[kind])
    if kind == 'l' and chance(.6): return pick(['{}::varchar', 'len({})', '{}[1]::varchar', 'to_json({})::varchar']).format(e)
    if kind == 't' and chance(.2): return f'length({e})'
    if kind == 'n' and chance(.2): return f"({e})::varchar || ts[1]"
    return e


def source():
    of = pick(['xs', 'xs', 'xs', 'ts', "string_split(s, ',')"])
    f = f'(select id, g, xs, ts, s, k, unnest({of}) v from t{pick(["", "", " where k > 0", " where g <> 2"])})'
    if of != 'xs': f = f'(select id, g, xs, ts, s, k, length(v) v from {f})'
    if chance(.25): f = f'(select a.*, w from {f} a {pick(["join", "left join"])} u using (id) where v < 9)'
    elif chance(.15): f = '(select t.*, w v from t join u using (id))'
    return f


bad = both = done = 0
for i in range(N):
    e, f = value(), source()
    where = pick(['', '', '', ' where v > 3', ' where v % 3 = 0', f' where {value(True)} is not null'])
    if chance(.12): e = f"cast({pick(['s', 'ts[1]'])} as int)"
    kind = R.randint(0, 5)
    if kind == 0: q = f'select {e} q, count(*), min(v) from {f}{where} group by q'
    elif kind == 1: q = f'select count(*), count({e}), min({e}), max({e}), count(distinct {e}) from {f}{where}'
    elif kind == 2: q = f'select id, v, {e} q, {value()} r from {f}{where} order by id, v, q, r limit 300'
    elif kind == 3: q = f'select g, max({e}), min({value()}) from {f}{where} group by g'
    elif kind == 4: q = f'select {e} q, {value()} r, sum(v) from {f}{where} group by q, r'
    else: q = f'select count(*), sum(v) from {f}{where}{" and" if where else " where"} {e} is not null'
    d = q.replace('from t', f"from '{D}/t.parquet' t").replace('join u ', f"join '{D}/u.parquet' u ")
    show = lambda v: 'NULL' if v is None else str(v).lower() if isinstance(v, bool) else v
    try:
        # Casts to text by DuckDB itself, so that both write values alike.
        r = con.execute(f'select columns(*)::varchar from ({q})').fetchall()
        want = sorted([show(v) for v in l] for l in r)
    except duckdb.Error as x: want = str(x).split('\n')[0]
    p = subprocess.run([BIN, '--no-init', *(['--workers', WORKERS] if WORKERS else []), f'select columns(*)::varchar from ({d})'], capture_output=True, text=True)
    got = sorted(list(csv.reader(io.StringIO(p.stdout)))[1:]) if p.returncode == 0 else p.stderr.strip().split('\n')[0]
    if p.returncode == 0: got = sorted(l if l else [''] for l in got)
    if isinstance(want, str) and isinstance(got, str): both += 1; continue
    done += 1
    if want != got:
        bad += 1
        less = lambda a, b: a if isinstance(a, str) else [l for l in a if isinstance(b, str) or l not in b][:2]
        print(f'BAD {q}\n   duckdb   {str(less(want, got))[:300]}\n   iceblood {str(less(got, want))[:300]}')
print(f'seed {seed}: {done} compared, {both} refused by both, {bad} bad')
sys.exit(bad > 0)
