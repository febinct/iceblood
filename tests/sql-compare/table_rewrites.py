"""table_rewrites.py BIN SEED N: random queries whose plans depend on what a table's scan knows (last() from row numbers, wide rows
found twice for limits above 1,024, scans shared with value subqueries, rounded dates as ranges, constant lists, MIN and MAX of
texts, keys of JSON), over an Iceberg table that iceblood wrote in several commits and then changed by DELETE, UPDATE, MERGE and
ALTER, against DuckDB. `last` has no order to compare, so its values must come from one row of the group that passes the filter."""
import csv, io, os, random, re, subprocess, sys, tempfile
import duckdb

BIN, seed, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
R = random.Random(seed)
C = R.choice
T = tempfile.TemporaryDirectory(prefix='iceblood-rewrites-')
D = duckdb.connect()
D.execute("set timezone = 'UTC'")
ROWS = C([90_000, 300_000])
bad = found = 0


def run(q, *more):
    p = subprocess.run([BIN, '--no-init', '--folder', T.name, '--mode', 'csv', *more, q], capture_output=True, text=True, timeout=170)
    if p.returncode:
        return p.stderr[:400]
    return [tuple('' if v == 'NULL' else v for v in r) for r in csv.reader(io.StringIO(p.stdout))][1:]


def rows(a, b, s):
    return f"""select i::bigint id, (hash(i, {s}) % 3000)::int k, ('v' || hash(i, 1) % 9)::varchar c, 'https://example.com/' || md5((i * {s})::varchar) u,
    case when hash(i, 2) % 7 > 0 then 'title ' || md5((i * 3)::varchar) || repeat('x', (i % 90)::int) end n,
    case when hash(i, 3) % 20 > 0 then timestamp '2023-12-20' + to_seconds((i * 7919) % 90000 * 700) end ts,
    (date '2024-01-01' + (hash(i, 4) % 900)::int)::date d, case when hash(i, 5) % 5 > 0 then (i * 104729) % 90000 end r, (hash(i, 6) % 10000)::decimal(10, 2) / 4 p,
    case when hash(i, 7) % 9 > 0 then list_transform(range((hash(i, 8) % 5)::bigint), lambda x: case when hash(i, x) % 6 > 0 then (hash(i, x, 1) % 12)::int end) end l,
    case when hash(i, 9) % 9 > 0 then '{{"a": ' || i % 50 || ', "' || (['b', 'c', 'b\\u0063', ''])[1 + (i // 100) % 4] || '": {{"t": "' || hash(i) % 40 || '"}}, "e": [1, ' || i % 7 || ']}}' end j
    from range({a}, {b}) x(i)"""


def change(q):
    """`q` on both sides."""
    got = run(q)
    if isinstance(got, str):
        print('REFUSED', q[:200], got)
        sys.exit(1)
    D.execute(q)


at = ROWS // C([1, 2, 3])
D.execute(f"copy ({rows(0, ROWS, 1)}) to '{T.name}/rows.parquet'")
change(f"create table t as select * from read_parquet('{T.name}/rows.parquet') where id < {at}")
while at < ROWS:
    to = min(ROWS, at + C([500, 20_000, 70_000]))
    change(f"insert into t select * from read_parquet('{T.name}/rows.parquet') where id >= {at} and id < {to}")
    at = to
for _ in range(C([0, 1, 2, 4])):
    change(C(["delete from t where id % 11 = 3", "delete from t where k < 40", "update t set n = null, l = [1, null] where k % 50 = 7", "update t set u = 'a' || u where id % 1000 = 1",
              "delete from t where c = 'v3' and id > 1000", "update t set d = date '2024-02-29', ts = timestamp '2024-02-29 23:59:59.999999' where id % 37 = 5",
              "merge into t using (select id, u from t where id % 501 = 2) s on t.id = s.id when matched then update set u = upper(s.u), r = -1", "delete from t where id between 5000 and 26000"]))
if R.random() < .3:
    change("alter table t add column late varchar")
    change("insert into t select id + 1000000, * exclude (id), 'late ' || id from read_parquet('" + T.name + "/rows.parquet') where id % 97 = 1")
D.execute('checkpoint')


def when(c):
    v = f"{C(['2023', '2024', '2024', '2025'])}-{R.randrange(1, 13):02}-{C(['01', '01', '01', '15'])}"
    f = C([f"date_trunc('{C(['month', 'month', 'year', 'quarter', 'week', 'day'])}', {c})", f'{c}::date', f'year({c})', f"date_trunc('month', {c})::date"])
    if f.startswith('year'):
        return f"{f} {C(['=', '<', '>=', '<>'])} {C([2023, 2024, 2025])}"
    if R.random() < .2:
        return f"{f} between date '{v}' and date '{v}' + {C([0, 31, 100])}"
    return f"{f} {C(['=', '=', '<', '<=', '>', '>=', '<>'])} {C(['date', 'timestamp'])} '{v}'"


def lists():
    items = ', '.join(R.sample(['0', '1', '3', '7', '11', '12', '-1', '2.5', 'null'], R.randrange(1, 4)))
    return C([f'list_has_any(l, [{items}])', f'list_has_all(l, [{items}])', f'not list_has_any([{items}], l)', f'len(list_intersect(l, [{items}])) = {C([0, 1, 2])}', f'coalesce(list_has_any(l, [{items}]), true)', f'l && [{items}]'])


def json():
    return C([f"json_contains(j, '{C([5, 1, 49])}')", """json_contains(j, '{"t": "7"}')""", """json_contains(j, '"3"')""", """json_contains(j, '{"a": 7}')""", "len(json_keys(j)) = 3", "list_contains(json_keys(j), 'bc')", "'c' = any(json_keys(j))", """json_contains(j, '{"bc": {}}')"""])


def cond():
    return C([lambda: when('ts'), lambda: when('d'), lists, json, lambda: f"c {C(['=', '<>', '>'])} 'v{R.randrange(9)}'", lambda: f'k {C(["<", ">", "="])} {R.randrange(3000)}', lambda: f"id {C(['<', '>='])} {R.randrange(ROWS)}", lambda: 'n is not null', lambda: 'p > 900.25', lambda: "u like '%ab%'"])()


def where(most=3):
    return ' and '.join(cond() for _ in range(R.randrange(1, most + 1)))


def few():
    return C(["c = 'v4'", "c in ('v1', 'v2')", 'k < 700', "d < date '2024-06-01'", when('d'), 'p < 500'])


def query():
    """A query, and whether its rows have an order."""
    kind = C(['rows', 'rows', 'value', 'value', 'count', 'count', 'texts', 'keys', 'last', 'last', 'last'])
    if kind == 'rows':
        key = C(['r', 'length(n)', 'p + k', 'ts', 'd', 'upper(u)', 'n', 'r % 1000', 'l', 'c', 'p * -1'])
        w = C(['', '', f' where {where(2)}'])
        many = C([5, 1000, 1025, 3000, 10_000, 20_000])
        q = f"select {C(['*', 'id, u, n', 'id, l, j', 'id, n', 'u, l, id, d'])} from t{w} order by {key} {C(['', 'desc'])} nulls {C(['first', 'last'])}, id{C(['', ' desc'])} limit {many}{C(['', '', f' offset {C([3, 900, 5000])}'])}"
        return C([q, q, f'select count(*), sum(id), min(u), max(n), sum(len(l)) from ({q})', f"select x.id, x.u, y.k from ({q.replace('select u, l, id, d', 'select id, u').replace('select *', 'select id, u').replace('select id, l, j', 'select id, u')}) x join (select distinct k from t where k < 500) y on x.id % 3000 = y.k"]) if 'select id, n ' not in q else q
    if kind == 'value':
        base, x = few(), C(['p', 'r', 'k', 'id', 'ts', 'len(l)', 'length(n)'])
        f = C(['avg', 'max', 'min', 'median', 'count']) if x not in ('ts',) else C(['max', 'min'])
        more = lambda: C(['', '', f' and {cond()}'])
        inner = f'(select {f}({x}) from t where {base}{more()})'
        rest = f"{x} {C(['>', '<', '>=', '<>'])} {inner}{C(['', '', ' * 0.5', ' + 1']) if x != 'ts' else ''} and {base}{more()}"
        return C([f'select count(*), sum(p), min(u), max(ts) from t where {rest}', f"select c, count(*), sum(r), max(n) from t where {rest} group by c", f'select id, u, l from t where {rest} order by id limit 200',
                  f'select count(*), (select count(*) from t where {base}), {inner} from t where {rest}', f'select a.c, count(*) from t a join (select k, count(*) n from t where {base} group by k) b on a.k = b.k where a.id in (select id from t where {rest}) group by a.c',
                  f'select count(*) from (select k, sum(p) s from t where {base} group by k having sum(p) > (select avg(p) * 3 from t where {base}))'])
    if kind == 'count':
        return C([f'select count(*) from t where {where(1)}', f'select count(*), min(d), max(ts) from t where {where()}', f'select count(*) filter (where {cond()}), count(*) filter (where {cond()}), count(*) from t', f'select c, count(*), sum(r) from t where {where()} group by c',
                  f'select ({cond()}) x, count(*), sum(id) from t group by 1', f'select count(*) from t where {cond()} or {cond()}', f'select count(*) from t where not ({where()})'])
    if kind == 'texts':
        return f"select {', '.join(C(['min', 'max']) + '(' + C(['u', 'n', 'c', 'j']) + ')' for _ in range(R.randrange(1, 5)))}{C(['', ', count(*)', ', min(id)', ', max(d)'])} from t{C(['', '', f' where {cond()}'])}"
    if kind == 'keys':
        return C(['select json_keys(j)::varchar x, count(*), sum(id) from t group by 1', f'select count(*), sum(len(json_keys(j))) from t where {where()}', "select x, count(*) from (select unnest(json_keys(j)) x from t) group by x", "select json_keys(j, '$.b')::varchar x, count(*) from t group by 1",
                  'select list_sort(list_intersect(l, [1, 3, null, 7]))::varchar x, count(*), min(id) from t group by 1', 'select count(distinct l), count(distinct json_keys(j)) from t', f'select l::varchar, count(*) from t where {cond()} group by l'])
    # Values of `last` from one row, checked against DuckDB's by a join with what it says the rows are.
    only = C(['', '', f' filter ({cond()})'.replace('(', '(where ', 1)])
    keys = C(['k', 'c', 'k % 50; c', 'd', "date_trunc('month', ts)", 'k'])
    cols = R.sample(['u', 'n', 'l', 'ts', 'r', 'p', 'd', 'c', 'j'], C([1, 2, 3]))
    return ('last', keys, only, cols, C(['', '', f' where {where(2)}']), C(['', ', count(*)', ', sum(p), max(u)', ', count(distinct c)']))


for _ in range(N):
    q = query()
    more = ['--workers', C(['1', '2', '4'])] + C([[], [], ['--memory', '200']])
    if isinstance(q, tuple):
        _, keys, only, cols, w, extra = q
        ks = [f'({k})' for k in keys.split('; ')]
        q = f"select {', '.join(f'{k} g{i}' for i, k in enumerate(ks))}, last(id){only} i, {', '.join(f'last({c}){only} x{i}' for i, c in enumerate(cols))}{extra} from t{w} group by {', '.join(str(i + 1) for i in range(len(ks)))}"
        test = only[len(' filter (where '):-1] if only else 'true'
        got = run(f"create or replace table a as {q}", *more)
        if isinstance(got, str):
            bad += 1
            print('BAD', q, '\n ', got, flush=True)
            continue
        same = ' and '.join([f'{k} is not distinct from a.g{i}' for i, k in enumerate(ks)] + [f't.{c} is not distinct from a.x{i}' for i, c in enumerate(cols)])
        inner = f"{'' if not w else w[7:] + ' and '}({test})"
        checks = f"""select (select count(*) from a), (select count(*) from a where i is null), (select count(*) from t join a on t.id = a.i where {same} and {inner})"""
        a = run(checks)
        groups = D.execute(f"select count(*), count(*) filter (where n = 0) from (select count(*) filter (where {test}) n from t{w} group by {keys.replace(';', ',')})").fetchone()
        ok = not isinstance(a, str) and int(a[0][0]) == groups[0] and int(a[0][1]) == groups[1] and int(a[0][2]) == groups[0] - groups[1]
        found += groups[0] > 0
        if not ok:
            bad += 1
            print('BAD', q, '\n ', a, groups, flush=True)
        continue
    got = run(q, *more)
    try:
        want = D.execute(q).fetchall()
    except duckdb.Error as e:
        want = 'error ' + str(e)[:200]
    if isinstance(want, str) and isinstance(got, str):
        continue
    if not isinstance(want, str):
        D.execute(f"copy ({q}) to '{T.name}/want.csv' (header, nullstr 'NULL')")
        with open(f'{T.name}/want.csv', newline='') as f:
            want = [tuple('' if v == 'NULL' else v for v in r) for r in csv.reader(f)][1:]
    found += len(want) > 0
    if not isinstance(got, str) and not isinstance(want, str) and not re.search(r'limit \d+( offset \d+)?$', q):
        got, want = sorted(got), sorted(want)
    if got != want:
        d = next((x for x in zip(got, want) if x[0] != x[1]), None) if not isinstance(got, str) and not isinstance(want, str) else None
        bad += 1
        print('BAD', ' '.join(more), q, '\n ', len(got), len(want), d or (got[:3], want[:3]), flush=True)
print(f'seed {seed}: {N} queries, {found} with rows, {bad} bad')
sys.exit(bool(bad))
