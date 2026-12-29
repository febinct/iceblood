"""Compares COUNT, MIN and MAX over whole tables, which come from what files say of themselves (pkg/engine/file_totals.blood), and
filters, orders and joins on columns without signs, whose bounds count since then (whole_bound in pkg/scan/unit.blood), with
DuckDB: python3 tests/sql-compare/file_totals.py BINARY SEED N
The files come from DuckDB, PyArrow and iceblood COPY, plus Iceberg tables with and without DELETE, covering >16-char common prefixes,
empty strings, NULLs, non-ASCII text, 300+ byte strings, all-null row groups, missing columns, missing statistics and mixed exactness."""
import csv, io, json, os, random, shutil, subprocess, sys, tempfile
from datetime import date, datetime, timedelta
from decimal import Decimal
import duckdb, pyarrow as pa, pyarrow.parquet as pq

BIN, SEED, N = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
rnd = random.Random(SEED)
con = duckdb.connect()
place = tempfile.mkdtemp()
warehouse = os.path.join(place, 'iceberg')
os.mkdir(warehouse)
TYPES = {'i': pa.int64(), 'a': pa.uint8(), 'b': pa.uint16(), 'c': pa.uint32(), 'd': pa.uint64(), 'e': pa.int8(), 'f': pa.int32(), 'g': pa.date32(),
         'h': pa.timestamp('us'), 'm': pa.timestamp('ms'), 'n': pa.timestamp('ns'), 'p': pa.decimal128(12, 2), 'q': pa.decimal128(30, 3), 'r': pa.float64(),
         's': pa.string(), 'sp': pa.string(), 'sl': pa.string(), 'u': pa.binary(), 't': pa.bool_()}
LONG_PREFIX = 'common-start-longer-than-sixteen-chars-'

def value(c, wild):
    t = rnd.random()
    if c in 'abcd':
        most = {'a': 255, 'b': 65535, 'c': 2**32 - 1, 'd': 2**64 - 1}[c]
        return rnd.choice([rnd.randint(0, 100), rnd.randint(0, most), most, most // 2, most // 2 + 1]) if wild else rnd.randint(20, 90)
    if c == 'e': return rnd.randint(-128, 127)
    if c in 'fi': return rnd.randint(-2**31, 2**31 - 1) if wild else rnd.randint(-50, 50)
    if c == 'g': return date(1960, 1, 1) + timedelta(days=rnd.randint(0, 30000))
    if c in 'hmn': return datetime(1960, 1, 1) + timedelta(milliseconds=rnd.randint(0, 3 * 10**12))
    if c == 'p': return Decimal(rnd.randint(-10**9, 10**9)) / 100
    if c == 'q': return Decimal(rnd.randint(-10**20, 10**20)) / 1000
    if c == 'r': return rnd.choice([rnd.uniform(-9, 9), float('nan')]) if t < .1 else rnd.uniform(-9, 9)
    if c == 's':
        if t < .15: return ''
        return ''.join(rnd.choice('abé日 ') for _ in range(rnd.randint(1, 40)))
    if c == 'sp':
        if t < .1: return ''
        return LONG_PREFIX + ''.join(rnd.choice('0123abé日') for _ in range(rnd.randint(1, 20)))
    if c == 'sl':
        # Mix short strings with 300+ byte strings so writers truncate or omit bounds on some files/row groups.
        if wild and t < .4:
            return rnd.choice(['a', 'm', 'z']) * rnd.randint(300, 420) + rnd.choice(['', 'é', '日本'])
        return rnd.choice(['', 'short', LONG_PREFIX + str(rnd.randint(0, 99)), 'é' * rnd.randint(1, 8)])
    if c == 'u': return bytes(rnd.randint(0, 255) for _ in range(rnd.randint(0, 12)))
    return t < .5

def write_iceblood_copy(src_path, dst_path):
    r = subprocess.run([BIN, '--no-init', f"copy (select * from '{src_path}') to '{dst_path}'"], capture_output=True, text=True)
    if r.returncode != 0: raise RuntimeError(f'iceblood COPY failed: {r.stderr}')

def table(k):
    """A folder of files written by DuckDB, PyArrow and iceblood COPY, with all-null row groups, missing columns,
    missing statistics and mixed exactness."""
    folder = os.path.join(place, f't{k}')
    os.mkdir(folder)
    lacking = k in (1, 4) or rnd.random() < .3
    wild = rnd.random() < .6
    nfiles = [1, 2, 5, 70][k % 4] if k < 4 else rnd.choice([1, 3, 6])
    for j in range(nfiles):
        n = rnd.choice([0, 1, 10, 180]) if j else 180
        cols = [c for c in TYPES if j == 0 or not lacking or c == 'i' or (not (j == 1 and c in ('sp', 'sl')) and rnd.random() < .85)]
        share = rnd.choice([0, 0, .2, 1]) if j else .1
        # Mix exactness across files: some files get 300+ byte strings, others stay short.
        file_wild = wild and (j % 2 == 0)
        arrays = {}
        for c in cols:
            vals = [None if rnd.random() < share else value(c, file_wild and rnd.random() < .6) for _ in range(n)]
            # Force an all-null first row group on multi-group files.
            if n >= 120 and j % 3 == 0 and c in ('s', 'sp', 'sl'):
                for idx in range(50): vals[idx] = None
            arrays[c] = pa.array(vals, TYPES[c])
        t = pa.table(arrays)
        path = os.path.join(folder, f'{j}.parquet')
        writer = j % 3 if j < 6 else rnd.randrange(3)
        if writer == 0:
            con.execute(f"copy t to '{path}' (format parquet, row_group_size {rnd.choice([50, 2048])})")
        elif writer == 1:
            no_stats = (k == 2 and j == 1) or rnd.random() < .12
            pq.write_table(t, path, row_group_size=50 if n >= 120 else rnd.choice([50, 1000]), write_statistics=not no_stats, write_page_index=rnd.random() < .5)
        else:
            stage = os.path.join(place, f'stage_{k}_{j}.parquet')
            pq.write_table(t, stage, row_group_size=50)
            write_iceblood_copy(stage, path)
            os.remove(stage)
    return f"read_parquet('{folder}/*.parquet'{', union_by_name=true' if lacking else ''})", False

def make_iceberg_tables():
    """Creates two Iceberg tables via iceblood (one clean, one with merge-on-read DELETE) and mirrors them in DuckDB."""
    specs = [('ice_clean', False), ('ice_del', True)]
    out = []
    for name, with_del in specs:
        ddl = (f"create table {name} (i BIGINT, s VARCHAR, sp VARCHAR, sl VARCHAR, u BLOB) "
               f"with ('write.delete.mode' = 'merge-on-read')")
        r = subprocess.run([BIN, '--no-init', '--folder', warehouse, ddl], capture_output=True, text=True)
        if r.returncode != 0: raise RuntimeError(r.stderr)
        con.execute(f"create table {name} (i BIGINT, s VARCHAR, sp VARCHAR, sl VARCHAR, u BLOB)")
        batches = [
            [(1, '', LONG_PREFIX + '0001-a', 'a' * 340, b'\x01\x02'),
             (2, 'alpha', LONG_PREFIX + '0001-b', 'short-min', b'\x03\x04')],
            [(3, None, None, None, None), (4, None, None, None, None)],
            [(5, 'étoile', LONG_PREFIX + '0002-é', LONG_PREFIX + 'mid', b'\xaa'),
             (6, '日本語', LONG_PREFIX + '0003-日本', 'z' * 350, b'\xff')],
            [(7, 'beta', LONG_PREFIX + '0002-m', 'zzz-short', b'\x10')],
        ]
        for batch in batches:
            vals_sql = []
            for i_v, s_v, sp_v, sl_v, u_v in batch:
                sv = 'NULL' if s_v is None else "'" + s_v.replace("'", "''") + "'"
                spv = 'NULL' if sp_v is None else "'" + sp_v.replace("'", "''") + "'"
                slv = 'NULL' if sl_v is None else "'" + sl_v.replace("'", "''") + "'"
                uv = 'NULL' if u_v is None else ("'\\x" + u_v.hex() + "'::BLOB")
                vals_sql.append(f"({i_v}, {sv}, {spv}, {slv}, {uv})")
            ins = f"insert into {name} values {', '.join(vals_sql)}"
            r = subprocess.run([BIN, '--no-init', '--folder', warehouse, ins], capture_output=True, text=True)
            if r.returncode != 0: raise RuntimeError(r.stderr)
            con.execute(ins)
        if with_del:
            d_sql = f"delete from {name} where i in (1, 6)"
            r = subprocess.run([BIN, '--no-init', '--folder', warehouse, d_sql], capture_output=True, text=True)
            if r.returncode != 0: raise RuntimeError(r.stderr)
            con.execute(d_sql)
        out.append((name, True))
    return out

def told(is_iceberg=False):
    cols = ['i', 's', 'sp', 'sl', 'u'] if is_iceberg else list(TYPES)
    c = rnd.choice(cols + ['s', 'sp', 'sl'])
    if c in ('s', 'sp', 'sl'):
        x = rnd.choice([c, c, c, c, f"upper({c})", f"{c} || 'x'", f"coalesce({c}, '')"])
        return rnd.choice([f'min({x})', f'max({x})', f'min({c}), max({c})', f'count({c})'])
    x = rnd.choice([c, c, c] + ([f'{c} + 3', f'-{c}', f'{c}::double', f'2 * {c} - 1', f'{c} // 7', f'{c} % 5', f'abs({c})'] if c in 'cefi' else [])
        + ([f'make_date({c}::int)'] if c in 'abf' else []) + ([f'year({c})', f"date_trunc('month', {c})", f'{c}::date', f'month({c})', f"{c} + interval 1 month", f'epoch_ms({c}::timestamp)'] if c in 'ghm' else [])
        + ([f'round({c}, 1)', f'{c}::int'] if c == 'p' else []) + ([f'{c}::varchar', f'coalesce({c}, {c})']))
    return rnd.choice(['count(*)', f'count({c})', f'min({x})', f'max({x})', f'min({x})', f'max({x})', f'count({x})'])

def query(t, is_iceberg):
    aggs = ', '.join(told(is_iceberg) for _ in range(rnd.randint(1, 3)))
    if is_iceberg:
        tc = rnd.choice(['s', 'sp', 'sl'])
        return rnd.choice([
            f'select min({tc}) from {t}', f'select max({tc}) from {t}',
            f'select min({tc}), max({tc}) from {t}',
            f'select {aggs} from {t}',
            f'select {aggs} from {t} where i > 2',
            f'select min({tc}) filter (where i > 1), max({tc}) from {t}',
            f'select i % 2, min({tc}), max({tc}) from {t} group by i % 2 order by all',
        ])
    c = rnd.choice('abcd')
    v = value(c, rnd.random() < .5)
    tc = rnd.choice(['s', 'sp', 'sl'])
    return rnd.choice([
        f'select min({tc}) from {t}', f'select max({tc}) from {t}',
        f'select min({tc}), max({tc}) from {t}',
        f'select {aggs} from {t}', f'select {aggs} from {t}',
        f'select {aggs} from (select * from {t}) where true',
        f'select {aggs} from {t} where {c} {rnd.choice(["<", ">", "=", "<>", ">="])} {v}',
        f'select count(*), min(i), max(i) from {t} where {c} between {v // 2} and {v}',
        f'select {c} from {t} where {c} is not null order by {c} {rnd.choice(["", "desc"])} limit {rnd.randint(1, 9)}',
        f'select {aggs}, sum(i) from {t}',
        f'select count(*) from {t} where i > (select min(f) from {t})',
        f'select {aggs} from {t} union all select {aggs} from {t} where i > 0',
        f'select count(*) from {t} x join (select max({c}) z from {t}) on x.{c} = z',
        f'select min({c}), count(*) from {t} group by i % 3 order by all',
    ])

def shown(x):
    if x is None: return ''
    if isinstance(x, bool): return str(x).lower()
    if isinstance(x, (bytes, bytearray, memoryview)): return bytes(x).hex()
    return 'nan' if x != x else str(x)

def is_no_scan(q, is_iceberg):
    args = [BIN, '--no-init'] + (['--folder', warehouse] if is_iceberg else []) + [f'explain (analyze, format json) {q}']
    r = subprocess.run(args, capture_output=True, text=True)
    if r.returncode != 0: return False
    plan = json.loads(r.stdout)
    return all(not p.get('scans') for p in plan.get('pipelines', []))

wrong = refused = no_scan_plain = no_scan_iceberg = 0
tables = [table(k) for k in range(6)] + make_iceberg_tables()
for _ in range(N):
    t, is_iceberg = rnd.choice(tables)
    q = query(t, is_iceberg)
    # Compare as text; blobs hex-encoded via hex() only if needed (DuckDB casts blob via \x.. consistently with iceblood).
    wrapped = f'select columns(*)::varchar from ({q})'
    try: want = [tuple(shown(x) for x in r) for r in con.execute(wrapped).fetchall()]
    except duckdb.Error: want = None
    cmd = [BIN, '--no-init'] + (['--folder', warehouse] if is_iceberg else []) + ['--workers', rnd.choice(['1', '4']), wrapped]
    r = subprocess.run(cmd, capture_output=True, text=True)
    got = [tuple('' if x == 'NULL' else x for x in row or ['']) for row in csv.reader(io.StringIO(r.stdout, newline=''))][1:] if r.returncode == 0 else None
    if want is None and got is None: refused += 1
    elif got is None or want is None or (got if 'limit' in q else sorted(got)) != (want if 'limit' in q else sorted(want)):
        wrong += 1
        print('WRONG', q, r.stderr[:200], 'got', (got or [])[:3], 'want', (want or [])[:3])
    elif 'where' not in q and 'group by' not in q and 'union' not in q and 'join' not in q and ('min(' in q or 'max(' in q):
        if is_no_scan(q, is_iceberg):
            if is_iceberg: no_scan_iceberg += 1
            else: no_scan_plain += 1
shutil.rmtree(place, ignore_errors=True)
print(f'seed {SEED}: {N} queries, {wrong} wrong, {refused} refused by both, {no_scan_plain + no_scan_iceberg} answered without a scan (plain={no_scan_plain}, iceberg={no_scan_iceberg})')
sys.exit(wrong > 0)
