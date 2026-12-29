"""open_files.py ICEBLOOD [SEED [ROUNDS]]: short filtered queries of many local Parquet files, some of which change between them.

A server keeps local files open from one query to the next, with their footers and the pages that it found in them, and reads their page
indexes and Bloom filters by themselves. Of a row group whose pages are cached decompressed it reads only the page headers, some of which are
long here. Few of the files have page indexes. Most filters leave few row groups, which are cut among workers. A small cache keeps some
pages of a row group and not others. Every answer is compared with DuckDB's. In each round files are added, deleted, renamed over and written in place."""
import os, random, shutil, socket, subprocess, sys, tempfile, time, urllib.request

import duckdb
import pyarrow as pa
import pyarrow.parquet as pq

binary = sys.argv[1]
seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
ROUNDS = int(sys.argv[3]) if len(sys.argv) > 3 else 4
rng = random.Random(seed)
root = tempfile.mkdtemp(prefix='iceblood-open-files-')
os.makedirs(root + '/t')
db = duckdb.connect()
db.execute(f'SET threads = 2; SELECT setseed({seed % 100 / 100})')
number = 0


def write(name, over=None):
    """A file of up to three row groups. `k` has long runs, `h` is spread, `s` are texts of both kinds."""
    global number
    number += 1
    groups, rows = rng.randrange(1, 4), rng.choice([40_000, 100_000, 150_000])
    db.execute(f"""CREATE OR REPLACE TABLE x AS SELECT {number * 10} + i // 60000 AS k, (hash(i, {number}) % 5000)::BIGINT AS h, i % 97 AS v,
        CASE WHEN i % 3 = 0 THEN '' ELSE 'text ' || hash(i) % 700 END AS s, repeat('long', 90) || i // 9000 AS l, date '2024-01-01' + (i // 50000)::INT AS d FROM range({groups * rows}) t(i)""")
    path = f'{root}/part'
    codec = rng.choice(['zstd', 'zstd', 'snappy', 'gzip', 'none'])
    if rng.random() < .5: db.execute(f"COPY x TO '{path}' (FORMAT parquet, ROW_GROUP_SIZE {rows}, COMPRESSION {codec.replace('none', 'uncompressed')})")
    else: pq.write_table(db.table('x').to_arrow_table(), path, row_group_size=rows, compression=codec, write_page_index=rng.random() < .3,
                         data_page_size=rng.choice([20_000, 1 << 20]), data_page_version=rng.choice(['1.0', '2.0']), use_dictionary=rng.choice([True, ['l'], ['l', 'v']]))
    if over and rng.random() < .5: shutil.copyfile(path, f'{root}/t/{name}')
    else: os.rename(path, f'{root}/t/{name}')


def query():
    k = rng.randrange(1, number + 3) * 10 + rng.randrange(8)
    where = rng.sample([rng.choice([f'k = {k}', f'k BETWEEN {k} AND {k + rng.choice([0, 3, 40])}', f'k IN ({k}, {k + 11})']), f'h = {rng.randrange(5000)}',
                        f'h IN ({rng.randrange(5000)}, {rng.randrange(5000)}, 6000)', "s <> ''", f"s = 'text {rng.randrange(800)}'", f'v < {rng.randrange(97)}', f"l < repeat('long', 90) || {rng.randrange(1, 9)}",
                        "d >= '2024-01-03'"], rng.choice([1, 2, 2, 3]))
    what = rng.choice(['count(*), sum(v), min(h)', "s, count(*) AS n", 'h, d, count(*) AS n', 'count(DISTINCT s), max(d)', 'min(l), max(l), sum(h)'])
    keys = {'s': 's', 'h': 'h, d'}.get(what[0]) if what[0] in 'sh' else None
    return f"SELECT {what} FROM '{root}/t/*.parquet' WHERE {' AND '.join(where)}" + (f' GROUP BY {keys} ORDER BY n DESC, {keys} LIMIT 20' if keys else '')


with socket.socket() as s:
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
server = subprocess.Popen([binary, 'serve', '--listen', f'127.0.0.1:{port}', '--queries', rng.choice(['1', '3']), '--workers', '6', '--allow-paths', '--no-init', '--cache-memory', str(rng.choice([8, 40, 1000])), '--folder', root],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
asked = bad = 0
try:
    for _ in range(200):
        try: socket.create_connection(('127.0.0.1', port)).close(); break
        except OSError: time.sleep(.05)
    for i in range(24): write(f'{i}.parquet')
    for r in range(ROUNDS):
        # Files that changed in the last two seconds aren't kept.
        if r % 2 == 0: time.sleep(2.2)
        for _ in range(40):
            sql = query()
            for _ in range(rng.choice([1, 2, 5])):
                asked += 1
                body = opener.open(urllib.request.Request(f'http://127.0.0.1:{port}/v1/query', sql.encode()), timeout=60).read()
                got = [tuple(x.values()) for x in pa.ipc.open_stream(body).read_all().to_pylist()]
                want = db.execute(sql).fetchall()
                if got != want: bad += 1; print(f'WRONG {sql}\n  {got[:3]}\n  not {want[:3]}')
        for _ in range(rng.randrange(1, 6)):
            names = os.listdir(root + '/t')
            how = rng.choice(['add', 'delete', 'replace', 'replace'])
            if how == 'delete': os.remove(f'{root}/t/{rng.choice(names)}')
            elif how == 'add': write(f'more{number}.parquet')
            else: write(rng.choice(names), True)
finally:
    server.terminate()
    server.wait()
    shutil.rmtree(root)
print(f'{asked} queries, {bad} wrong')
sys.exit(bad > 0)
