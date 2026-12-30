# file_mix.py BIN SEED N: scans over many small Parquet files of a few schemas that differ in order, types, nullability and missing
# columns, from DuckDB and pyarrow, with one or several row groups, every codec and pages that hardly shrink. Each query runs twice
# in one process, so that the second reads cached footers and pages, and files are rewritten between rounds. Groups by near-unique texts take
# pages out of the cache. Against DuckDB. For pkg/parquet/meta.blood, pkg/pages, pkg/exec/spill.blood. Needs duckdb and pyarrow.
import csv, io, os, random, subprocess, sys, tempfile
import duckdb, pyarrow as pa, pyarrow.parquet as pq

BIN, seed, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
R = random.Random(seed)
D = tempfile.mkdtemp(prefix='iceblood-files-')
pick, chance = R.choice, lambda p: R.random() < p
con = duckdb.connect()
con.execute('set threads = 2')
COLS = {'a': 'bigint', 'b': 'int', 's': 'varchar', 'h': 'varchar', 'd': 'double', 't': 'timestamp', 'e': 'date', 'l': 'int[]', 'm': 'decimal(12,2)'}
EXPR = {'a': '(hash(i, {k}) % 100000)::bigint', 'b': "case when i % 11 = {k} % 11 then null else (i // {w})::int end", 's': "case when i % 7 = 3 then null else 'v' || (hash(i, {k}) % {w} * 13) end",
        'h': "md5((i * 31 + {k})::varchar) || case when i % 3 = 0 then md5(i::varchar) else '' end", 'd': '(hash(i) % 1000) / 8.0 - {k}', 't': "timestamp '2020-01-01' + interval (i * {w}) minute", 'e': "date '2020-01-01' + (i % 900)::int",
        'l': '[i::int, null, {k}]', 'm': '((hash(i, 5) % 100000) / 100)::decimal(12,2)'}
narrow = {'a': 'int', 'd': 'float', 'm': 'decimal(9,2)'}


def schema():
    names = [c for c in COLS if chance(.85)] or ['a']
    if 'a' not in names: names.append('a')
    R.shuffle(names)
    return [(c, narrow[c] if c in narrow and chance(.25) else COLS[c]) for c in names]


def write(path, sch, n):
    k, w = R.randint(0, 40), pick([1, 3, 50, 5000])
    sel = ', '.join(f"({EXPR[c].format(k=k, w=w)})::{t} as {c}" for c, t in sch)
    q = f'select {sel} from range({R.randint(0, 50) * 100}, {n} + 5000) r(i) limit {n}'
    codec, group = pick(['snappy', 'snappy', 'lz4_raw', 'zstd', 'uncompressed', 'gzip']), pick([2048, 4096, 10000, 1000000])
    if chance(.5): con.execute(f"copy ({q}) to '{path}' (format parquet, codec '{codec}', row_group_size {group}{', dictionary_size_limit 1' if chance(.3) else ''})")
    else:
        pq.write_table(con.execute(q).to_arrow_table(), path, compression={'lz4_raw': 'lz4', 'uncompressed': 'none'}.get(codec, codec), row_group_size=group, use_dictionary=chance(.6), data_page_size=pick([4096, 65536, 1 << 20]),
                       write_page_index=chance(.5), data_page_version=pick(['1.0', '2.0']), write_statistics=chance(.8))


def query(files, sch):
    names = [c for c, _ in sch]
    f = f"read_parquet({files}{', union_by_name = true' if len({tuple(s) for s in SCH}) > 1 else ''})"
    def cond():
        c = pick(names)
        return {'a': f'a {pick("<>")} {R.randint(0, 100000)}', 'b': pick([f'b between {R.randint(0, 900)} and {R.randint(900, 9000)}', 'b is null']), 's': pick([f"s = 'v{R.randint(0, 50) * 13}'", "s like '%3'", 's is not null']), 'h': f"h < '{pick('123456789abcdef')}'",
                'd': f'd > {R.randint(-30, 100)}', 't': f"t < timestamp '2020-0{R.randint(1, 9)}-11'", 'e': f"e >= date '2021-0{R.randint(1, 9)}-01'", 'l': f'l[1] % {R.randint(2, 9)} = 1', 'm': f'm < {R.randint(1, 1000)}'}[c]
    where = ' where ' + pick([' and ', ' or ']).join(cond() for _ in range(R.randint(1, 3))) if chance(.6) else ''
    k = R.randint(0, 5)
    cols = R.sample(names, R.randint(1, min(4, len(names))))
    if k == 0: return f'select count(*) from {f}{where}'
    if k == 1: return f"select {', '.join(f'count({c}), min({c}), max({c}), count(distinct {c})' for c in cols if c != 'l') or 'count(*)'} from {f}{where}"
    if k == 2: return f"select {', '.join(cols)} from {f}{where} order by all limit {R.randint(1, 300)}"
    if k == 3: return f"select {', '.join(cols[:2])}, count(*), sum(a) from {f}{where} group by all"
    if k == 4 and 'h' in names: return f'select h, count(*) c, min(a) from {f}{where} group by h order by c desc, h limit 50'
    return f"select count(*), sum(hash_len) from (select distinct {', '.join(cols)}, length({'h' if 'h' in names else 'a::varchar'}) hash_len from {f}{where})"


def norm(v):
    if v is None or v == 'NULL': return 'NULL'
    try: return f'{float(v):.9g}'
    except (ValueError, TypeError): return str(v)


bad = both = done = 0
while done + both < N:
    SCH = [schema() for _ in range(pick([1, 1, 2, 3]))]
    many = R.randint(1, 14)
    paths = [f'{D}/f{i:02}.parquet' for i in range(many)]
    for p in paths: write(p, pick(SCH), pick([1, 40, 3000, 9000, 30000]))
    # What all of a query's files may lack is left out.
    have = {n for p in paths for n in con.execute(f"select list(name) from parquet_schema('{p}')").fetchone()[0]}
    sch = [(c, t) for c, t in COLS.items() if c in have]
    qs = []
    for _ in range(10):
        some = sorted(R.sample(paths, R.randint(1, many)))
        qs.append(query(some, [x for x in sch if x[0] in {n for p in some for n in con.execute(f"select list(name) from parquet_schema('{p}')").fetchone()[0]}]))
    opts = [] if chance(.5) else ['--workers', '1'] if chance(.5) else ['--memory', '600']
    run = []
    for q in qs + R.sample(qs, 10): run.append(f"select columns(*)::varchar from ({q})"); run.append("select '--end--' q")
    p = subprocess.run([BIN, '--no-init', *opts, ';\n'.join(run)], capture_output=True, text=True)
    # Each ends with the name of the column that says so.
    out = [x.removesuffix('q\n') for x in p.stdout.split('--end--\n')]
    order = [r[len('select columns(*)::varchar from ('):-1] for r in run[::2]]
    for i, q in enumerate(order):
        try: want = sorted([norm(v) for v in l] for l in con.execute(f'select columns(*)::varchar from ({q})').fetchall())
        except duckdb.Error as x: want = str(x).split('\n')[0]
        if i < len(out) - 1:
            got = sorted([norm(v) for v in l] for l in list(csv.reader(io.StringIO(out[i])))[1:])
        else: got = p.stderr.strip().split('\n')[-2:]
        if isinstance(want, str):
            both += 1; break
        done += 1
        if want != got:
            bad += 1
            print(f"BAD {' '.join(opts)} [{i}{' again' if i >= 10 else ''}] {q}\n   duckdb   {str([l for l in want if l not in got][:2])[:300]}\n   iceblood {str([l for l in got if l not in want][:2])[:300]}")
            if isinstance(got, list) and got and isinstance(got[0], str): break
print(f'seed {seed}: {done} compared, {both} refused by DuckDB, {bad} bad')
sys.exit(bad > 0)
