"""encrypted.py BIN SEED N: random queries over DuckLake tables whose Parquet files are encrypted, against DuckDB: files with several row
groups and many pages per column chunk, every codec, both page versions, texts with and without a dictionary, lists and structs,
deletes in files of their own and columns added later. tests/ducklake/compare.py has every type and change, but a few rows per file."""
import csv, io, os, random, subprocess, sys, tempfile
import duckdb

BIN, seed, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
R = random.Random(seed)
C = R.choice
T = tempfile.TemporaryDirectory(prefix='iceblood-encrypted-')
D = duckdb.connect()
D.execute("set timezone = 'UTC'")
D.execute(f"attach 'ducklake:sqlite:{T.name}/c.sqlite' as lake (data_path '{T.name}/data', encrypted, data_inlining_row_limit 0)")
codec = C(['uncompressed', 'snappy', 'zstd', 'lz4', 'gzip'])
settings = {'parquet_compression': codec, 'parquet_version': C([1, 2]), 'parquet_row_group_size': C([10_000, 60_000, 500_000])}
for k, v in settings.items():
    D.execute(f"call lake.set_option('{k}', '{v}')")
ROWS = C([40_000, 250_000])


def rows(a, b):
    return f"""select i::bigint id, (hash(i) % 3000)::int k, 'v' || hash(i, 1) % 9 c, 'https://example.com/' || md5(i::varchar) u, case when hash(i, 2) % 7 > 0 then 'title ' || i % 5000 end n,
    case when hash(i, 3) % 20 > 0 then timestamp '2024-01-01' + to_seconds(i * 700) end ts, (date '2024-01-01' + (hash(i, 4) % 900)::int)::date d, (i * 104729) % 90000 / 8.0::double r,
    (hash(i, 6) % 10000)::decimal(10, 2) / 4 p, i % 3 = 0 b, case when hash(i, 7) % 9 > 0 then list_transform(range((hash(i, 8) % 5)::bigint), lambda x: (hash(i, x) % 12)::int) end l,
    case when i % 4 > 0 then {{'a': i % 100, 'b': 'x' || i % 1000}} end o, (i // 5000)::int s, hash(i)::hugeint * 1000 h from range({a}, {b}) x(i)"""


at = ROWS // C([1, 2, 4])
D.execute(f'create table lake.t as {rows(0, at)}')
if R.random() < .3:
    D.execute(f"alter table lake.t set partitioned by ({C(['c', 'year(d)', 'b'])})")
while at < ROWS:
    to = min(ROWS, at + C([3000, 70_000]))
    D.execute(f'insert into lake.t {rows(at, to)}')
    at = to
for _ in range(R.randrange(4)):
    D.execute(C(['delete from lake.t where id % 11 = 3', 'delete from lake.t where k < 40', "update lake.t set n = null where k % 50 = 7", 'delete from lake.t where id between 5000 and 26000', "update lake.t set u = 'a' || u where id % 1000 = 1"]))
if R.random() < .3:
    D.execute("alter table lake.t add column late varchar default 'none'")
    D.execute(f"insert into lake.t select *, 'late ' || id from ({rows(ROWS, ROWS + 2000)})")


def cond():
    return C([lambda: f"id {C(['<', '>=', '='])} {R.randrange(ROWS)}", lambda: f"c {C(['=', '<>', '>'])} 'v{R.randrange(9)}'", lambda: f's = {R.randrange(50)}', lambda: f'k {C(["<", ">", "="])} {R.randrange(3000)}', lambda: 'n is null', lambda: f"n = 'title {R.randrange(5000)}'",
              lambda: "u like '%abc%'", lambda: f"ts < timestamp '2024-02-01' + interval ({R.randrange(300)}) day", lambda: 'list_contains(l, 3)', lambda: 'o.a = 7', lambda: 'b', lambda: 'h > 9000000000000000000000', lambda: f"d = date '2024-01-01' + {R.randrange(900)}", lambda: f'r between {R.randrange(5000)} and {R.randrange(5000, 11000)}'])()


def query():
    w = C(['', ' where ' + ' and '.join(cond() for _ in range(R.randrange(1, 4)))])
    cols = R.sample(['id', 'k', 'c', 'u', 'n', 'ts', 'd', 'r', 'p', 'b', 'l', 'o', 'h'], R.randrange(1, 5))
    return C([f"select {', '.join(cols)} from lake.t{w} order by {C(['id', 'ts, id', 'u desc', 'k, id', 'n desc nulls last, id'])} limit {C([5, 100, 3000])}",
              f"select count(*){''.join(f', min({x}), max({x}), count({x})' for x in cols if x not in ('o', 'l', 'b'))} from lake.t{w}",
              f'select {C(["c", "k % 20", "n", "d", "b", "o.b", "l::varchar"])} g, count(*), sum(p), min(u), max(ts), sum(len(l)) from lake.t{w} group by 1',
              f'select count(*), sum(x.k) from lake.t x join (select distinct k from lake.t{w}) y on x.k = y.k', f'select k, last(id) is not null, any_value(c) is not null from lake.t{w} group by k',
              f'select max(s), sum(o.a), max(o.b), count(distinct u), sum(r) from lake.t{w}', f"select c, arg_max(u, id), arg_min(n, id) from lake.t{w} group by c"])


bad = found = 0
for _ in range(N):
    q = query()
    more = ['--workers', C(['1', '4'])] + C([[], [], ['--memory', '200']])
    p = subprocess.run([BIN, '--no-init', '--mode', 'csv', *more, f"set timezone = 'UTC'; attach 'ducklake:sqlite:{T.name}/c.sqlite' as lake; {q}"], capture_output=True, text=True, timeout=170)
    got = p.stderr[:400] if p.returncode else [tuple('' if v == 'NULL' else v for v in r) for r in csv.reader(io.StringIO(p.stdout))]
    D.execute(f"copy ({q}) to '{T.name}/want.csv' (header, nullstr 'NULL')")
    with open(f'{T.name}/want.csv', newline='') as f:
        want = [tuple('' if v == 'NULL' else v for v in r) for r in csv.reader(f)]
    found += len(want) > 1
    if not isinstance(got, str):
        got = got[-len(want):]
        got, want = got[1:], want[1:]
        if ' limit ' not in q:
            got, want = sorted(got), sorted(want)
    if got != want:
        bad += 1
        print('BAD', settings, *more, q, '\n ', got if isinstance(got, str) else next((x for x in zip(got, want) if x[0] != x[1]), (len(got), len(want))), flush=True)
print(f'seed {seed}: {N} queries, {found} with rows, {bad} bad')
sys.exit(bool(bad))
