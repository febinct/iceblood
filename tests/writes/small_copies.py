"""small_copies.py BIN SEED N: COPY, CREATE TABLE AS and INSERT of random queries under limits of 60 to 400 MB, over files of very different sizes, against DuckDB:
the rows, their order where the query or the order of the files gives one, and that files are sorted and whole."""
import glob, os, random, shutil, subprocess, sys, tempfile
import duckdb

BIN, seed, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
R = random.Random(seed)
C = R.choice
T = tempfile.TemporaryDirectory(prefix='iceblood-small-')
D = duckdb.connect()
os.mkdir(f'{T.name}/in')
at = 0
for i in range(C([2, 5, 12])):
    n = C([300, 20_000, 200_000, 900_000 if i < 2 else 5000])
    D.execute(f"""copy (select i id, hash(i) % 1000 k, (hash(i, 1) % 30)::int p, md5(i::varchar) || repeat('ab', (i % {C([1, 40])})::int) u, i / 7.0 d, case when i % 5 > 0 then [i, i + 1] end l, 'c' || i % 40 c
        from range({at}, {at + n}) r(i)) to '{T.name}/in/{i:02}.parquet' (row_group_size {C([2048, 30_000, 122_880])}, compression {C(['snappy', 'zstd', 'uncompressed'])})""")
    at += n
FILES = f"'{T.name}/in/*.parquet'"
D.execute(f'create view v as select id, k, p, u, d, l, c from read_parquet({FILES})')
HASH = 'select count(*), sum(hash(id, k, p, u, d, l, c)::hugeint) from '
bad = refused = 0
for _ in range(N):
    where = C(['', '', ' where k < 500', ' where p = 3', ' where id % 3 = 0'])
    order = C(['', '', '', ' order by u', ' order by k, id', ' order by id desc'])
    q = f"select id, k, p, u, d, l, c from {{}}{where}{order}"
    if not order and R.random() < .3:
        q = f"select id, k, p, u, d, l, c from {{}} join (select unnest(range(1000)) k2, k2 % 2 z) on k = k2{where}"
    memory = C([60, 100, 150, 250, 400])
    kind = C(['copy', 'copy', 'parts', 'csv', 'table', 'insert', 'sorted'])
    out = f'{T.name}/out'
    shutil.rmtree(out, ignore_errors=True)
    os.mkdir(out)
    from_ = q.format(f'read_parquet({FILES})')
    s = {'copy': f"copy ({from_}) to '{out}/x.parquet' (row_group_size {C([5000, 122_880, 500_000])}{C(['', ', compression zstd'])})", 'parts': f"copy ({from_}) to '{out}/x' (partition_by ({C(['p', 'c', 'p, c'])}), format parquet, write_partition_columns true)", 'csv': f"copy ({from_}) to '{out}/x.csv' (header)",
         'table': f"create table t as {from_}", 'insert': 'create table t (id bigint, k bigint, p int, u varchar, d double, l bigint[], c varchar) partitioned by (p)', 'sorted': 'create table t (id bigint, k bigint, p int, u varchar, d double, l bigint[], c varchar)'}[kind]
    todo = [s] + ([f'insert into t {from_}'] if kind in ('insert', 'sorted') else [])
    if kind == 'sorted': todo.insert(1, 'alter table t write ordered by u')
    failed = ''
    for x in todo:
        p = subprocess.run([BIN, '--no-init', '--folder', out, '--memory', str(memory if x is todo[-1] else 1000), '--workers', C(['1', '2', '4']), '--temp', T.name, x], capture_output=True, text=True, timeout=180)
        if p.returncode: failed = p.stderr[:300]; break
    if failed:
        refused += 1
        print('REFUSED', memory, todo[-1][:300].replace(T.name, 'T'), failed.replace(T.name, 'T'), flush=True)
        if 'memory' not in failed: bad += 1
        continue
    if kind in ('table', 'insert', 'sorted'):
        p = subprocess.run([BIN, '--no-init', '--folder', out, f"copy t to '{out}/t.parquet'"], capture_output=True, text=True)
        assert not p.returncode, p.stderr
        got = f"read_parquet('{out}/t.parquet')"
    else:
        got = f"read_csv('{out}/x.csv', header = true, columns = {{id: 'bigint', k: 'ubigint', p: 'int', u: 'varchar', d: 'double', l: 'bigint[]', c: 'varchar'}})" if kind == 'csv' else f"read_parquet('{out}/x{'/**/*' if kind == 'parts' else ''}.parquet')"
    cast = '(select id::bigint id, k::bigint k, p::int p, u, round(d, 6) d, l, c::varchar c from '
    a, b = D.execute(HASH + cast + got + ')').fetchone(), D.execute(HASH + cast + f'({q.format("v")}))').fetchone()
    why = '' if a == b else f'rows {a} {b}'
    # Whole order: one output file has the rows as the query or the files have them.
    if not why and kind in ('copy', 'csv'):
        key = {' order by u': 'u >= lag(u) over ()', ' order by k, id': '(k, id) > (lag(k) over (), lag(id) over ())', ' order by id desc': 'id < lag(id) over ()', '': 'id > lag(id) over ()'}[order]
        off = D.execute(f'select count(*) from (select {key} ok, row_number() over () n from {got}) where not ok and n > 1').fetchone()[0]
        if off and (order or 'join' not in q): why = f'{off} rows out of order'
    if why:
        bad += 1
        print('BAD', memory, todo[-1].replace(T.name, 'T'), why, flush=True)
print(f'seed {seed}: {N} writes, {refused} refused, {bad} bad')
sys.exit(bool(bad))
