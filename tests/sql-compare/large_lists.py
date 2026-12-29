"""large_lists.py BIN SEED N: random queries that unnest lists of texts, make other texts of the elements and join them, where the
texts of one batch take more than the worker's room for strings (1 MB), so that it drops some while the batch goes on. The lists
come from JSON, from columns, and from functions over both. Against DuckDB."""
import csv, io, os, random, subprocess, sys, tempfile
import duckdb

BIN, seed, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
R = random.Random(seed)
C = R.choice
T = tempfile.TemporaryDirectory(prefix='iceblood-large-lists-')
P = T.name + '/t.parquet'
D = duckdb.connect()
ROWS, SOME, WIDE = C([3_000, 12_000]), C([5, 17, 40]), C([1, 30, 90])
D.execute(f"""copy (with x as (select i::bigint id, (i % 7)::int g, (hash(i) % {SOME + 1})::bigint n, repeat('y', (hash(i, 1) % {WIDE + 1})::bigint) y from range({ROWS}) r(i)),
    e as (select *, case when id % 13 > 0 then list_transform(range(n), lambda k: case when (id + k) % 11 > 0 then 'v' || k || '_' || (case when k % 3 = 0 then id % 50 else id end) || y end) end l from x)
    select id, g, l, case when id % 13 > 0 then list_transform(range(n), lambda k: {{'a': 'a' || k || '_' || id || y, 'b': k}}) end s, to_json(l)::varchar a,
    case when id % 17 > 0 then '{{' || array_to_string(list_transform(range(n), lambda k: '"k' || k || '_' || id % 900 || y || '": ' || k), ', ') || '}}' end j,
    'p' || id % 50 || y p from e) to '{P}' (row_group_size 5000)""")
bad = found = refused = 0


def run(q, *more):
    p = subprocess.run([BIN, '--no-init', '--mode', 'csv', *more, q], capture_output=True, text=True, timeout=170)
    if p.returncode:
        return (p.stderr or p.stdout)[:500] or str(p.returncode)
    return sorted(tuple('' if v == 'NULL' else v for v in r) for r in list(csv.reader(io.StringIO(p.stdout)))[1:])


def lists(depth=0):
    """A list of texts."""
    k = R.randrange(14 if depth < 2 else 6)
    if k < 6:
        return C(['l', 'json_keys(j)', "from_json(a, '[\"VARCHAR\"]')", 'a::json::varchar[]', "json_extract_string(a, '$[*]')", 'l'])
    x = lists(depth + 1)
    return C([f"list_transform({x}, lambda x: x || '{C('ab')}')", f"list_transform({x}, lambda x: upper(x))", f"list_filter({x}, lambda x: x > 'k2')", f'list_sort({x})', f'list_sort(list_distinct({x}))[:9]',
              f'{x}[2:]', f'list_concat({x}, {lists(depth + 1)})', f'[p, {x}[1], {x}[2]]', f'string_split(array_to_string({x}, \',\'), \',\')', f'coalesce({x}, [p])', f'list_reverse({x})'])


def text(e):
    return C([e, f'upper({e})', f"{e} || '-' || g", f"replace({e}, 'y', 'zz')", f"concat({e}, p)", f"reverse({e})", f"regexp_replace({e}, '_.*', '')", f"coalesce({e}, p)", f"substr({e}, 2, 9)"])


def totals(e):
    f = text(e)
    return f"count({f}) c, min({text(e)}) lo, max({text(e)}) hi, count(distinct {f}) d, sum(length({f})) s, sum(hash_of({f})) h".replace('hash_of(', 'ascii(right(').replace('ascii(right(' + f + ')', 'ascii(right(' + f + ', 1))')


def query():
    k = R.randrange(9)
    if k == 0:
        return f"select g, {totals('x')} from (select g, p, unnest({lists()}) x from t) group by g"
    if k == 1:
        return f"select g, count(*) filter (where {C(['p', chr(39) + 'v1_1' + chr(39), 'upper(p)'])} {C(['=', '<', '<>'])} {C(['any', 'all'])}({lists()})) c, count(*) n from t group by g"
    if k == 2:
        return f"select g, {totals('x')} from (select g, p, unnest({lists()}) x, unnest({lists()}) z from t) group by g"
    if k == 3:
        return f"select t.g, {totals('u.x')} from t, unnest({lists()}) u(x) where {text('u.x')} > 'b' group by t.g".replace('|| g', '|| t.g')
    if k == 4:
        return f"select {text('x')} v, count(*) n, min({text('x')}) lo from (select g, p, unnest({lists()}) x from t where id % 5 = 1) group by 1 order by n desc, v nulls last, lo nulls last limit 50"
    if k == 5:
        return f"select g, {totals('x')} from (select t.g, t.p, unnest({lists().replace('p,', 't.p,').replace('[p]', '[t.p]')}) x from t join (select id % 400 m, p q from t where id < 1200) w on t.id % 400 = m where id < 1600) group by g"
    if k == 6:
        return f"select g, {totals('x')} from (select g, p, unnest(list_transform(s, lambda v: v.a)) x from t union all select g, p, unnest({lists()}) from t) group by g"
    if k == 7:
        return f"select g, {totals('x')} from (select g, p, unnest({lists()}) x from t) q where {C(['', 'not '])}exists (select 1 from (select unnest({lists()}) y from t where id < 300) r where r.y = q.x) group by g"
    return f"select g, {totals('x')} from (select g, p, unnest({lists()}) x from (select g, p, l, a, j, id, unnest({lists()}) o from t where id % 40 = 3) where o > 'k') group by g"


for i in range(N):
    q = query()
    q = f"with t as (select * from read_parquet('{P}')) " + q
    try:
        want = D.execute(q).fetchall()
    except duckdb.Error as e:
        refused += 1
        if '-v' in sys.argv:
            print('DuckDB refuses', str(e)[:200], q[80:])
        continue
    want = sorted(tuple('' if v is None else str(v) for v in r) for r in want)
    found += len(want) > 0
    got = run(q, *C([[], ['--workers', '1'], ['--workers', '3'], ['--memory', '400']]))
    if got != want:
        bad += 1
        print('DIFFERENT' if isinstance(got, list) else 'FAILED', seed, i, q, '\n  got ', str(got)[:500], '\n  want', str(want)[:500], flush=True)
print(f'{N} queries over {ROWS} rows, {found} with rows, {refused} refused by DuckDB, {bad} wrong')
sys.exit(1 if bad else 0)
