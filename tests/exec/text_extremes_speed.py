"""text_extremes_speed.py BIN..: latency of MIN and MAX of strings against DuckDB, on local files, on one thread and on four.

Covers grouped/filtered scans (8M and 12M rows) and whole-table MIN/MAX of 4 18-byte text columns (rising, falling, random,
2,000 distinct values) over 6,000,000 rows in files with 1, 2, 6, and 49 row groups, 1 and 4 workers, warm, data cache off.
"""
import os, platform, re, shutil, statistics, subprocess, sys, tempfile, time
import duckdb

W = tempfile.mkdtemp()
db = duckdb.connect()
db.execute('SET enable_progress_bar = false')
db.execute(f"""COPY (SELECT 'val' || ((i * 7919) % 1000) v, 'name' || lpad(((i * 2654435761) % 8000000)::VARCHAR, 9, '0') u, i % 100 f
               FROM range(8000000) t(i)) TO '{W}/t.parquet'""")
# 12 million rows of 1.5 million keys that return at random, so that a string that leads in one worker mostly loses in the merge.
db.execute(f"""COPY (SELECT (hash(i, 1) % 1500000)::INT k, md5(i::VARCHAR) || (i % 1000) s FROM range(12000000) t(i)) TO '{W}/k.parquet'""")

# Whole-table MIN/MAX shapes: 6M rows, 4 18-byte text columns, 1, 2, 6 and 49 row groups.
RG_SHAPES = [(1, 6_000_000), (2, 3_000_000), (6, 1_000_000), (49, 122_880)]
for rgs, rg_size in RG_SHAPES:
    db.execute(f"""COPY (
        SELECT 'row_' || lpad(i::VARCHAR, 14, '0') rising,
               'row_' || lpad((5999999 - i)::VARCHAR, 14, '0') falling,
               'rnd_' || lpad(((i * 2654435761) % 6000000)::VARCHAR, 14, '0') rand,
               'val_' || lpad(((i * 7919) % 2000)::VARCHAR, 14, '0') few
        FROM range(6000000) t(i)
    ) TO '{W}/rg{rgs}.parquet' (ROW_GROUP_SIZE {rg_size})""")


def median(run, times=7):
    out = []
    for _ in range(times):
        t = time.perf_counter()
        run()
        out.append((time.perf_counter() - t) * 1000)
    return round(statistics.median(out))


def warm_duckdb(sql, threads, runs=7):
    db.execute(f'SET threads = {threads}')
    out = []
    want = None
    for _ in range(runs):
        t = time.perf_counter()
        want = db.execute(sql).fetchone()[0]
        out.append((time.perf_counter() - t) * 1000)
    return want, statistics.median(out[1:])


def warm_iceblood(binary, sql, workers, want, runs=7):
    p = subprocess.run([binary, '--no-init', '--workers', str(workers), '--cache-memory', '0', '--repeat', str(runs), sql],
                       capture_output=True, text=True, check=True)
    took = [int(t) / 1000.0 for t in re.findall(r'time_us=(\d+)', p.stdout + p.stderr)]
    if want not in p.stdout:
        sys.exit(f'{binary} mismatch on {sql}: got {p.stdout[:200]}, want {want}')
    return statistics.median(took[1:])


print(f'machine: {platform.machine()}, {os.cpu_count()} cores, DuckDB {duckdb.__version__}', flush=True)
if '--footer-only' not in sys.argv:
    bins = [a for a in sys.argv[1:] if not a.startswith('--')]
    db.execute('SET threads = 4')
    for f in ['max(s)', 'first(s ORDER BY k)']:
        sql = f"SELECT count(*), min(m) FROM (SELECT k, {f} m FROM '{W}/k.parquet' GROUP BY k)"
        ours = [median(lambda: subprocess.run([b, '--no-init', '--workers', '4', sql], capture_output=True, check=True), 3) for b in bins]
        print(f'{f} of 1.5M groups, 4 threads: iceblood {ours} ms, DuckDB {median(lambda: db.execute(sql).fetchall(), 3)} ms', flush=True)
    db.execute('SET threads = 1')
    for q in ['SELECT max(v), min(v) FROM t WHERE f < 90', 'SELECT f, max(v) FROM t GROUP BY f', 'SELECT f, max(u) FROM t GROUP BY f']:
        sql = q.replace(' t ', f" '{W}/t.parquet' ")
        ours = [median(lambda: subprocess.run([b, '--no-init', '--workers', '1', sql], capture_output=True, check=True)) for b in bins]
        print(f'{q:<46} iceblood {ours} ms, DuckDB {median(lambda: db.execute(sql).fetchall())} ms', flush=True)
else:
    bins = [a for a in sys.argv[1:] if not a.startswith('--')]

print('\n--- Whole-table MIN/MAX (6M rows, 18-byte text, warm, --cache-memory 0) ---', flush=True)
for rgs, _ in RG_SHAPES:
    path = f'{W}/rg{rgs}.parquet'
    for col in ('rising', 'falling', 'rand', 'few'):
        for fn in ('min', 'max'):
            sql = f"SELECT {fn}({col}) FROM '{path}'"
            row = [f'{rgs:>2}rg {fn}({col:<7})']
            for w in (1, 4):
                want, d_ms = warm_duckdb(sql, w)
                ib_ms = [warm_iceblood(b, sql, w, want) for b in bins]
                ib_str = '/'.join(f'{x:.2f}' for x in ib_ms)
                row.append(f'{w}w: ib={ib_str} ms ddb={d_ms:.2f} ms')
            print('  '.join(row), flush=True)
shutil.rmtree(W, ignore_errors=True)
