"""UNNEST of long lists beside other columns, against DuckDB: python3 tests/sql-compare/long_lists.py PROGRAM SEED N

Workers share a batch of rows whose lists have 65,536 elements or more. So the tables have few rows and lists of 60,000 to 300,000
elements, and the queries drop some rows first and read texts, lists, structs, maps and lists of lists beside the elements. Each query
runs with 4 workers and with 1 or little memory. Every other table is an Iceberg table with rows deleted by position.
"""
import collections
import json
import os
import random
import subprocess
import sys
import tempfile

import duckdb

PROGRAM, SEED, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
R = random.Random(SEED)
D = duckdb.connect()
DIR = tempfile.mkdtemp()
os.chdir(DIR)
D.execute(f"set memory_limit='3GB'; set threads=2; set temp_directory='{DIR}/spill'; set max_temp_directory_size='1GB'")
# What is read of a column beside the elements: a value that sorts and groups alike in both engines.
READ = {
    'g': ['g'], 's': ['s'], 'f': ['f'], 'ts': ['ts[1]', 'ts[-1]', 'len(ts)', 'array_to_string(ts, \'/\')'], 'st': ['st.b', 'st.a', 'st.c[2]'], 'ys': ['ys[2]', 'list_sum(ys)'],
    'm': ["m['k']", 'cardinality(m)'], 'll': ['ll[2][1]', 'len(ll[1])'], 'ls': ['ls[1].p', 'ls[2].q'], 'xs': ['xs[2]', 'len(xs)'], 't1': ['t1'], 'y': ['y'],
}


def run(args, sql):
    return subprocess.run([PROGRAM, '--no-init', '--folder', DIR, *args, '--mode', 'json', sql], capture_output=True, text=True, timeout=300)


def make(k):
    """A table `t{k}`, in both engines."""
    n = R.choice([3, 24, 200])
    big = R.choice([60000, 150000, 300000]) if n < 100 else R.choice([3000, 20000])
    every = R.choice([1, 4, 7]) if n < 100 else R.choice([5, 20])
    D.execute(f"""create or replace table t as select i::bigint id, (i % 5)::int g, case when i % 6 = 1 then null else 's' || i end s, case when i % 9 = 4 then null else ['t' || i, 'u', null] end ts,
        {{'a': i, 'b': 'x' || i, 'c': [i, i * 2]}} st, i * 1.5::double f, map(['k', 'l' || i], [i, -i]) m, [[i], [i + 1, 7]] ll, [{{'p': i, 'q': 'q' || i}}, {{'p': 0, 'q': null}}] ls, [i, i + 1] ys,
        case when i % {every} = 0 then list_transform(range({big} + i), lambda x: case when x % 97 = 5 then null else x end) when i % 3 = 1 then null when i % 3 = 2 then [] else [i] end xs,
        case when i % {every} = 1 then list_transform(range({big} // 2), lambda x: 'w' || (x % 1000)) else ['q'] end ws from range({n}) t(i)""")
    D.execute(f"copy t to '{DIR}/p{k}.parquet' (row_group_size {R.choice([2048, 122880])})")
    if k % 2 == 0:
        return f"'{DIR}/p{k}.parquet'"
    gone = R.choice(['id % 7 = 2', 'id in (0, 5)', 'g = 3'])
    for sql in (f"create table t{k} as from '{DIR}/p{k}.parquet'", f"delete from t{k} where {gone}"):
        p = run([], sql)
        assert p.returncode == 0, p.stderr
    D.execute(f"delete from t where {gone}")
    return f't{k}'


def text(v):
    if v is None:
        return 'NULL'
    try:
        return f'{float(v):.12g}'
    except ValueError:
        return str(v)


def query():
    """A query, and one with the same rows for DuckDB, whose lateral UNNEST keeps the list beside each of its elements: 30 GB for 60,000."""
    where = R.choice(['', 'where g <> 2', 'where g = 1 or id = 0', 'where id % 3 = 0', 'where s is not null', 'where g < 4', "where st.b <> 'x3'", 'where ts is not null'])
    of = R.sample([c for c in READ if c not in ('t1', 'y')], R.randint(1, 4))
    cols = ['id'] + of
    if R.random() < .2:
        cols.append('ts[1] t1')
        of.append('t1')
    xs = R.choice(['xs', 'xs', 'ws'])
    number = xs == 'xs'
    form = R.randrange(7)
    base = f'(select * from T {where}) b'
    plain = None
    if form < 2:
        src = f"select {', '.join(cols)}, unnest({xs}) v from T {where}"
    elif form == 2:
        src = f"select {', '.join(cols)}, unnest({xs}) v, unnest({R.choice(['ys', 'ts', 'xs'])}) y from T {where}"
    elif form == 3:
        src = f"select {', '.join(cols)}, u.v from {base} left join unnest(b.{xs}) u(v) on true"
        plain = f"select {', '.join(cols)}, unnest(case when len({xs}) > 0 then {xs} else [null] end) v from T {where}"
    elif form == 4:
        src = f"select {', '.join(cols)}, u.v from {base}, unnest(b.{xs}) u(v)"
        plain = f"select {', '.join(cols)}, unnest({xs}) v from T {where}"
    elif form == 5:
        src = f"select {', '.join(cols)}, case when o % 5 = 1 then null else u.v end v from {base}, unnest(b.{xs}) with ordinality u(v, o)"
        plain = f"select * exclude (o) replace (case when o % 5 = 1 then null else v end as v) from (select {', '.join(cols)}, unnest({xs}) v, unnest(range(1, len({xs}) + 1)) o from T {where})"
    else:
        src = f"select {', '.join(cols)}, y, unnest({xs}) v from (select *, unnest({R.choice(['ys', 'ts', 'ws[1:3]'])}) y from T {where})"
        of.append('y')
    above = R.choice(['', '', 'where v % 1000 < 900', 'where v % 7 = 3', 'where v is null'] if number else ['', '', "where v <> 'w5'", "where v like 'w1%'", 'where v is null'])
    o, o2 = R.choice(READ[R.choice(of)]), R.choice(READ[R.choice(of)])
    q = R.choice([
        f'select id, min({o}) a, max({o}) b, max({o2}) c, count(*) n, count(v) o from ({src}) {above} group by id order by id',
        f'select {o} k, count(*), max(v), min(id), max({o2}) from ({src}) {above} group by 1 order by 1 nulls last',
        f'select count(*), count(distinct id), sum(id), count({o}) a, max({o}) b, min({o2}) c from ({src}) {above}',
        f'select id, {o} k, v from ({src}) {above} order by id desc, v nulls last, k nulls last limit 20',
        f'select id, {o} k, {o2} l, count(distinct v) from ({src}) {above} group by 1, 2, 3 order by 1, 2 nulls last, 3 nulls last',
    ])
    return q, q.replace(src, plain or src)


bad, why, table = 0, collections.Counter(), ''
for i in range(N):
    if i % 6 == 0:
        table = make(i // 6)
    q, reference = query()
    try:
        want = [[text(x) for x in r] for r in D.execute(reference.replace(' T ', ' t ')).fetchall()]
    except duckdb.Error as e:
        why['DuckDB: ' + str(e)[:60]] += 1
        continue
    q = q.replace(' T ', f' {table} ')
    for args in (['--workers', '4'], R.choice([['--workers', '1'], ['--workers', '3', '--memory', R.choice(['20', '60', '150'])]])):
        p = run(args, q)
        if p.returncode != 0:
            # Too little memory is an answer, any other failure isn't.
            small = 'memory' in p.stderr and '--memory' in args
            why[p.stderr.strip()[:90]] += 1
            bad += not small
            if not small:
                print('BAD', *args, q, '\n ', p.stderr.strip()[:300], flush=True)
            continue
        got = [[text(x) for x in r.values()] for r in json.loads(p.stdout)]
        if got != want:
            bad += 1
            print('BAD', *args, q, '\n  got ', [g for g, w in zip(got, want) if g != w][:3], len(got), '\n  want', [w for g, w in zip(got, want) if g != w][:3], len(want), flush=True)
print(f'long_lists seed {SEED}: {N} queries, {bad} bad', dict(why))
if bad == 0:
    subprocess.run(['rm', '-r', '--', DIR], check=True)
sys.exit(bad > 0)
