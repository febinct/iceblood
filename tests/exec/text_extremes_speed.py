"""text_extremes_speed.py [--ordered] BIN..: latency and rows read of MIN, MAX and ORDER BY .. LIMIT of strings
(with BIGINT controls) against DuckDB, on local files, warm, data cache off.

Includes:
1. Grouped and whole-table MIN/MAX of strings (8M and 12M rows) on 1 and 4 threads.
2. Ordered scans over 6M rows with 6 row groups (ROW_GROUP_SIZE 1048576) and 49 row groups (ROW_GROUP_SIZE 122880),
   with WHERE hash(n) % 7 <> 3, warm, --cache-memory 0, with 1, 2 and 4 workers:
   max(n)/max(text) rising, max(rn)/max(md5) random, min(dn)/min(dt) falling,
   ORDER BY .. LIMIT 10 and LIMIT 1000 for rising and random BIGINT and text.
"""
import os, platform, re, shutil, statistics, subprocess, sys, tempfile, time
import duckdb

args = sys.argv[1:]
ordered_only = False
if '--ordered' in args:
    ordered_only = True
    args.remove('--ordered')
BINS = [os.path.abspath(b) for b in args]

W = tempfile.mkdtemp(prefix='iceblood-text-speed-')
db = duckdb.connect()
db.execute('SET enable_progress_bar = false')


def median(run, times=5):
    run()  # warm
    out = []
    for _ in range(times):
        t = time.perf_counter()
        run()
        out.append((time.perf_counter() - t) * 1000)
    return round(statistics.median(out), 1)


def rows_read(bin_path, workers, sql):
    p = subprocess.run(
        [bin_path, '--no-init', '--cache-memory', '0', '--workers', str(workers), 'EXPLAIN ANALYZE ' + sql],
        capture_output=True, text=True, check=True,
    )
    m = re.search(r'read ([\d,]+) rows', p.stdout)
    return int(m.group(1).replace(',', '')) if m else -1


def time_bin(bin_path, workers, sql, times=5):
    return median(
        lambda: subprocess.run(
            [bin_path, '--no-init', '--cache-memory', '0', '--workers', str(workers), sql],
            capture_output=True, check=True,
        ),
        times=times,
    )


def time_duck(workers, sql, times=5):
    db.execute(f'SET threads = {workers}')
    return median(lambda: db.execute(sql).fetchall(), times=times)


try:
    print(f'machine: {platform.machine()}, cpus: {os.cpu_count()}, DuckDB: {duckdb.__version__}', flush=True)

    if not ordered_only:
        db.execute(f"""COPY (SELECT 'val' || ((i * 7919) % 1000) v, 'name' || lpad(((i * 2654435761) % 8000000)::VARCHAR, 9, '0') u, i % 100 f
                       FROM range(8000000) t(i)) TO '{W}/t.parquet'""")
        # 12 million rows of 1.5 million keys that return at random, so that a string that leads in one worker mostly loses in the merge.
        db.execute(f"""COPY (SELECT (hash(i, 1) % 1500000)::INT k, md5(i::VARCHAR) || (i % 1000) s FROM range(12000000) t(i)) TO '{W}/k.parquet'""")

        db.execute('SET threads = 4')
        for f in ['max(s)', 'first(s ORDER BY k)']:
            sql = f"SELECT count(*), min(m) FROM (SELECT k, {f} m FROM '{W}/k.parquet' GROUP BY k)"
            ours = [median(lambda b=b: subprocess.run([b, '--no-init', '--workers', '4', sql], capture_output=True, check=True), 3) for b in BINS]
            print(f'{f} of 1.5M groups, 4 threads: iceblood {ours} ms, DuckDB {median(lambda: db.execute(sql).fetchall(), 3)} ms', flush=True)
        db.execute('SET threads = 1')
        for q in ['SELECT max(v), min(v) FROM t WHERE f < 90', 'SELECT f, max(v) FROM t GROUP BY f', 'SELECT f, max(u) FROM t GROUP BY f']:
            sql = q.replace(' t ', f" '{W}/t.parquet' ")
            ours = [median(lambda b=b: subprocess.run([b, '--no-init', '--workers', '1', sql], capture_output=True, check=True)) for b in BINS]
            print(f'{q:<46} iceblood {ours} ms, DuckDB {median(lambda: db.execute(sql).fetchall())} ms', flush=True)

    # 6M rows with 6 row groups (1,048,576 rows each) and 49 row groups (122,880 rows each).
    for label, rg_size in [('6 row groups', 1048576), ('49 row groups', 122880)]:
        path = f'{W}/ord_{rg_size}.parquet'
        db.execute(f"""COPY (
            SELECT i::BIGINT n,
                   (6000000 - i)::BIGINT dn,
                   (hash(i) >> 1)::BIGINT rn,
                   'Customer#' || lpad((i + 1)::VARCHAR, 9, '0') t,
                   'Customer#' || lpad((6000000 - i)::VARCHAR, 9, '0') dt,
                   md5(i::VARCHAR) md
            FROM range(6000000) r(i)
        ) TO '{path}' (ROW_GROUP_SIZE {rg_size})""")

        shapes = [
            ('max(n), rising BIGINT',             f"SELECT max(n) FROM '{path}' WHERE hash(n) % 7 <> 3"),
            ('max(text), rising Customer#',       f"SELECT max(t) FROM '{path}' WHERE hash(n) % 7 <> 3"),
            ('max(rn), random BIGINT',            f"SELECT max(rn) FROM '{path}' WHERE hash(n) % 7 <> 3"),
            ('max(md5), random text',             f"SELECT max(md) FROM '{path}' WHERE hash(n) % 7 <> 3"),
            ('min(dn), falling BIGINT',           f"SELECT min(dn) FROM '{path}' WHERE hash(n) % 7 <> 3"),
            ('min(dt), falling text',             f"SELECT min(dt) FROM '{path}' WHERE hash(n) % 7 <> 3"),
            ('ORDER BY n DESC LIMIT 10 (rising)', f"SELECT n FROM '{path}' WHERE hash(n) % 7 <> 3 ORDER BY n DESC LIMIT 10"),
            ('ORDER BY t DESC LIMIT 10 (rising)', f"SELECT t FROM '{path}' WHERE hash(n) % 7 <> 3 ORDER BY t DESC LIMIT 10"),
            ('ORDER BY n DESC LIMIT 1000 (ris)',  f"SELECT n FROM '{path}' WHERE hash(n) % 7 <> 3 ORDER BY n DESC LIMIT 1000"),
            ('ORDER BY t DESC LIMIT 1000 (ris)',  f"SELECT t FROM '{path}' WHERE hash(n) % 7 <> 3 ORDER BY t DESC LIMIT 1000"),
            ('ORDER BY rn DESC LIMIT 10 (rand)',  f"SELECT rn FROM '{path}' WHERE hash(n) % 7 <> 3 ORDER BY rn DESC LIMIT 10"),
            ('ORDER BY md DESC LIMIT 10 (rand)',  f"SELECT md FROM '{path}' WHERE hash(n) % 7 <> 3 ORDER BY md DESC LIMIT 10"),
            ('ORDER BY rn DESC LIMIT 1000 (rnd)', f"SELECT rn FROM '{path}' WHERE hash(n) % 7 <> 3 ORDER BY rn DESC LIMIT 1000"),
            ('ORDER BY md DESC LIMIT 1000 (rnd)', f"SELECT md FROM '{path}' WHERE hash(n) % 7 <> 3 ORDER BY md DESC LIMIT 1000"),
        ]

        print(f'\n=== {label} (6,000,000 rows, warm, --cache-memory 0) ===', flush=True)
        for name, sql in shapes:
            parts = []
            for b in BINS:
                rr = [rows_read(b, w, sql) for w in (1, 2, 4)]
                ms = [time_bin(b, w, sql, times=5) for w in (1, 2, 4)]
                parts.append(f"{os.path.basename(b)} rows={rr[0]:,}|{rr[1]:,}|{rr[2]:,} ms={ms[0]}|{ms[1]}|{ms[2]}")
            dms = [time_duck(w, sql, times=5) for w in (1, 2, 4)]
            parts.append(f"DuckDB ms={dms[0]}|{dms[1]}|{dms[2]}")
            print(f'{name:<36} ' + '  '.join(parts), flush=True)
finally:
    shutil.rmtree(W, ignore_errors=True)
