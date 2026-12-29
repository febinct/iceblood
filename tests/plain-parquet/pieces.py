"""Row groups that go to many workers in pieces, through a small page cache, with other queries beside them, against DuckDB.
Usage: pieces.py BIN SEED N [CLIENTS]. Each of N rounds writes Parquet files (few large row groups or hundreds of small ones, pages of 1 KB to 8 MB, V1 and V2,
with and without page indexes and dictionaries, sorted and not), starts a server with 2 to 32 workers and a page cache of 0 to 200 MB, and sends
14 queries three times each from CLIENTS (4) at once. Many of the queries take long per row, so that running row groups are cut. All answers are totals or have one order."""
import concurrent.futures as F, http.client, os, random, socket, subprocess, sys, tempfile, time
import duckdb, pyarrow as pa, pyarrow.parquet as pq
B, SEED, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3]); CLIENTS = int(sys.argv[4]) if len(sys.argv) > 4 else 4

def write(R, db, dir, f, at):
    """File f, whose u begins at `at`. Returns the rows and a description."""
    C = R.choice; many = R.random() < .4
    rows = C([20000, 90000]) if many else C([70000, 250000, 500000]); group = C([64, 300, 2048]) if many else C([65536, 122880, 300000, 10**6])
    runs = C([1, 50, 3000, 40000]); long = C([1, 1, 8, 40])
    t = db.sql(f"""select i + {at} u, case when {C(['true', 'false'])} then i // {C([10, 5000])} else (hash(i, 1) % 100000)::bigint end s, (hash(i // {runs}, 2) % 50)::int g,
        case when hash(i // {C([1, 700])}, 3) % 5 = 0 then null else (hash(i, 4) % {C([10, 90000])})::bigint end n, repeat('text ', {long}) || (hash(i // {C([1, 9000])}, 5) % {C([30, 5000, 10**6])}) t,
        case when i % 11 = 0 then null else 'k' || (hash(i, 6) % 300) end k, (hash(i, 7) % 100000) / 8 x, date '2020-01-01' + (i // {C([1, 300])} % 2000)::int d,
        (hash(i, 9) % 1000000)::decimal(12, 2) m, case when i % 13 = 0 then null else list_transform(range((i % 4)::bigint), lambda q: q + i) end l
        from range({rows}) r(i) order by i""").to_arrow_table()
    page, comp, v, index = C([1000, 20000, 100000, 1 << 20, 8 << 20]), C(['zstd', 'snappy', 'none', 'lz4']), C(['1.0', '2.0']), R.random() < .7
    words = C([True, False, ['t', 'k', 'g'], ['k']]); batch = C([1024, 1024, 100, 7777])
    pq.write_table(t, f'{dir}/{f}.parquet', row_group_size=group, data_page_size=page, compression=comp, data_page_version=v, write_page_index=index, use_dictionary=words, write_batch_size=batch)
    return rows, f'{f}: {rows} rows, groups {group}, pages {page} {comp} v{v} index {index} dictionaries {words} batch {batch} text x{long} runs {runs}'

def made(R, dir, files, rows):
    C = R.choice; all = rows[-1]; one = R.randrange(files)
    src = f"read_parquet('{dir}/*.parquet')" if R.random() < .6 else f"read_parquet('{dir}/{one}.parquet')"
    a = R.randrange(all); few = C([3, 50, 1000, 50000])
    filters = [f'u between {a} and {a + few}', f'u % {C([2, 1000, 20011])} = 1', f's < {C([5, 90, 4000, 60000])}', f'g = {R.randrange(50)}', f'g in ({R.randrange(50)}, {R.randrange(50)}, 7)', 'n is null', f'n < {C([3, 500])}',
        f"k = 'k{R.randrange(300)}'", f"t like '%{R.randrange(100)}'", f"d >= date '2020-01-01' + {R.randrange(2000)}", f'x > {R.randrange(12500)}', 'k is not null', f'm < {R.randrange(1000000)}',
        # Slow per row.
        f"regexp_matches(t, '(x|e+|t).*[{R.randrange(10)}]$')", f"md5(t) < '{C('27bd')}'", f"levenshtein(t, 'text 123') > {C([4, 8, 40])}"]
    w = R.sample(filters, C([0, 1, 1, 2, 3])); where = ' where ' + ' and '.join(w) if w else ''; more = ' and ' if w else ' where '
    sums = C(['count(*), sum(u), sum(u * u % 1000003), min(u), max(u)', 'count(*), sum(u), count(n), sum(n), max(t), min(k), sum(x), sum(m), min(d)', 'count(*), sum(length(t)), sum(u % 1009 * length(coalesce(k, \'\')))',
        "count(*), sum(u), max(md5(t || u))", 'sum(length(sha256(t))), sum(u), count(k)', 'count(*), sum(len(l)), sum(list_sum(l)), sum(u)'])
    small = f"(select distinct on (n) n n2, u u2 from read_parquet('{dir}/{one}.parquet') where n < {C([5, 60])} and u % 7 = 1 order by n, u)"
    return C([lambda: f'select {sums} from {src}{where}', lambda: f'select {sums} from {src}{where}', lambda: f'select g, {sums} from {src}{where} group by g order by g',
        lambda: f'select t, count(*) c, sum(u) from {src}{where} group by t order by c desc, t limit {C([1, 10, 500])}', lambda: f'select k, g, count(*) c from {src}{where} group by k, g order by c desc, k, g limit {C([3, 40])}',
        lambda: f'select u, t, n, l from {src}{where} order by {C(["u", "u desc", "s, u", "t, u", "n desc nulls last, u"])} limit {C([1, 20, 3000])}',
        lambda: f'select count(*), sum(u), sum(u2), max(t) from {src} join {small} on n = n2{where}', lambda: f'select count(*), sum(a.u % 1000), sum(b.u % 77) from {src} a join (select u, g h from {src} where u % 20011 < 3) b on a.g = b.h',
        lambda: f'select {sums} from {src} where s in (select s from {src} where u % 9973 = 5)', lambda: f'select count(*), sum(v), sum(u) from (select u, unnest(l) v from {src}{where})',
        lambda: f'select count(distinct t), count(distinct n), count(distinct u) from {src}{where}',
        lambda: f"select filename[-9:], count(*), sum(file_row_number), sum(file_row_number * (u % 1000)) from read_parquet('{dir}/*.parquet', filename = true, file_row_number = true){where} group by 1 order by 1"])()

def shown(v): return None if v is None else float(f'{v:.10g}') if isinstance(v, float) else [shown(x) for x in v] if isinstance(v, (list, tuple)) else str(v)

def one_round(seed):
    R = random.Random(seed); C = R.choice; bad = []; refused = 0
    with tempfile.TemporaryDirectory(prefix='iceblood-pieces-') as dir:
        db = duckdb.connect(config={'threads': 4}); files = C([1, 1, 2, 5]); rows, told = [0], []
        for f in range(files): n, d = write(R, db, dir, f, rows[-1]); rows.append(rows[-1] + n); told.append(d)
        asked = []
        while len(asked) < 14:
            q = made(R, dir, files, rows)
            try: asked.append((q, shown(db.execute(q).fetchall())))
            except duckdb.Error as e:
                refused += 1
                if refused > 50: raise e
        db.close()
        with socket.create_server(('127.0.0.1', 0)) as s: port = s.getsockname()[1]
        args = ['--workers', C(['2', '4', '8', '16', '32']), '--cache-memory', C(['0', '1', '4', '20', '200'])]; log = open(dir + '/log', 'w+')
        server = subprocess.Popen([B, 'serve', '--no-init', '--folder', dir, '--allow-paths', *args, '--listen', f'127.0.0.1:{port}'], stdout=log, stderr=log)
        try:
            for _ in range(200):
                try: socket.create_connection(('127.0.0.1', port), 1).close(); break
                except OSError: time.sleep(.05)
            def ask(turn):
                q, want = turn; c = http.client.HTTPConnection('127.0.0.1', port, timeout=100)
                try:
                    c.request('POST', '/v1/query', q); a = c.getresponse(); body = a.read()
                    if a.status != 200: got = body[-300:].decode(errors='replace')
                    else: got = shown([list(r) for r in zip(*(x.to_pylist() for x in pa.ipc.open_stream(body).read_all().columns))])
                except Exception as e: got = repr(e)
                finally: c.close()
                return None if got == want else (q, got[:3] if isinstance(got, list) else got, want[:3])
            turns = asked * 3; R.shuffle(turns)
            with F.ThreadPoolExecutor(CLIENTS) as ex: bad = [x for x in ex.map(ask, turns) if x]
            if server.poll() is not None: log.seek(0); bad.append(('the server ended', server.returncode, log.read()[:1500]))
        finally: server.terminate(); server.wait()
    return len(turns), bad, ' '.join(args) + '; ' + '; '.join(told)

if __name__ == '__main__':
    asked = wrong = 0
    for seed in range(SEED * 1000, SEED * 1000 + N):
        n, bad, told = one_round(seed); asked += n; wrong += len(bad)
        if bad: print(f'BAD {seed} {len(bad)} of {n}: {told}', *(f'  {q}\n    got {g}\n    want {w}' for q, g, w in bad[:3]), sep='\n', flush=True)
    print(f'pieces {SEED}: {asked} answers, {wrong} bad'); sys.exit(wrong > 0)
