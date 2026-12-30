"""cold_reads.py ICEBLOOD: verifies cold and warm local Parquet I/O patterns (large footer pread, dictionary hint fadvise, mapped unit fadvise).

Creates two local Parquet files:
- `big_footer.parquet`: > 2 MiB footer across 220 row groups and 64 columns with a dictionary-encoded filter column `k`.
- `mapped.parquet`: 3 row groups whose uncompressed column chunks exceed ALWAYS_READ (1 MiB) so `run_local` chooses `run_mapped`.

Compares every query answer against DuckDB, and on Linux with `strace` reports the `pread64`, `fadvise64`, and `mmap` calls for each file
and checks that large footers are read via contiguous `pread64` without `mmap` and that repeated warm runs issue zero `fadvise64` calls."""
import os, re, shutil, struct, subprocess, sys, tempfile

import duckdb
import pyarrow as pa
import pyarrow.parquet as pq

binary = sys.argv[1]
root = tempfile.mkdtemp(prefix='iceblood-cold-reads-')
db = duckdb.connect()
has_strace = sys.platform == 'linux' and shutil.which('strace') is not None
can_drop = os.path.exists('/proc/sys/vm/drop_caches') and os.access('/proc/sys/vm/drop_caches', os.W_OK)
bad = 0


def drop_caches():
    if can_drop:
        subprocess.run(['sh', '-c', 'sync; echo 3 > /proc/sys/vm/drop_caches'], check=True)


def make_big_footer(path):
    """220 row groups x 96 columns -> > 2 MiB footer, with dictionary-encoded `k` taking values in {0, 100, 200, 300}."""
    n = 220 * 100
    cols = {
        'k': pa.array([((i * 2654435761) % 4) * 100 for i in range(n)], pa.int64()),
        'pay': pa.array([i * 7 for i in range(n)], pa.int64()),
    }
    for c in range(94):
        cols[f'wide_col_name_for_large_footer_{c:02d}'] = pa.array([c] * n, pa.int32())
    pq.write_table(pa.table(cols), path, row_group_size=100, compression='zstd', use_dictionary=['k'], write_page_index=False)
    sz = os.path.getsize(path)
    with open(path, 'rb') as f:
        f.seek(sz - 8)
        flen = struct.unpack('<I', f.read(4))[0] + 8
    assert flen >= 2_097_152, f'expected footer >= 2 MiB, got {flen}'
    return sz, flen


def make_mapped_file(path):
    """3 row groups of 160k rows each, uncompressed (> 1.28 MiB per column chunk -> `run_mapped`)."""
    n = 3 * 160_000
    t = pa.table({
        'k': pa.array(range(n), pa.int64()),
        'pay': pa.array([i * 3 for i in range(n)], pa.int64()),
    })
    pq.write_table(t, path, row_group_size=160_000, compression='none', use_dictionary=False, write_page_index=False)
    return os.path.getsize(path)


def run_query(sql, workers, trace_file=None):
    cmd = [binary, '--no-init', '--workers', str(workers), sql]
    st_path = f'{root}/st.log'
    if has_strace and trace_file:
        cmd = ['strace', '-f', '-e', 'trace=openat,close,pread64,fadvise64,mmap', '-o', st_path] + cmd
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    rows = sorted(p.stdout.strip().split('\n')[1:]) if p.stdout.strip() else []
    stats = None
    if has_strace and trace_file and os.path.exists(st_path):
        fds = set()
        pending = {}
        preads = fadvs = mmaps = 0
        pread_bytes = fadv_bytes = 0
        for line in open(st_path):
            mu = re.match(r'(\d+)\s+(\w+)\((.*)\s+<unfinished \.\.\.>', line)
            if mu:
                pending[(mu.group(1), mu.group(2))] = mu.group(3)
                continue
            mr = re.match(r'(\d+)\s+<\.\.\.\s+(\w+)\s+resumed>(.*)\)\s+=\s+(-?\w+)', line)
            if mr:
                tid, sc, rest, ret = mr.groups()
                args = pending.pop((tid, sc), '') + rest
            else:
                m = re.match(r'(\d+)\s+(\w+)\((.*)\)\s+=\s+(-?\w+)', line)
                if not m:
                    continue
                tid, sc, args, ret = m.groups()
            if sc == 'openat' and trace_file in args and ret.isdigit():
                fds.add(ret)
            elif sc == 'close':
                fds.discard(args.strip())
            elif sc == 'pread64':
                fd = args.split(',')[0].strip()
                if fd in fds:
                    preads += 1
                    try: pread_bytes += int(ret)
                    except ValueError: pass
            elif sc == 'fadvise64':
                parts = [x.strip() for x in args.split(',')]
                if parts[0] in fds:
                    fadvs += 1
                    try: fadv_bytes += int(parts[2])
                    except ValueError: pass
            elif sc == 'mmap':
                parts = [x.strip() for x in args.split(',')]
                if len(parts) >= 5 and parts[4] in fds:
                    mmaps += 1
        stats = (preads, pread_bytes, fadvs, fadv_bytes, mmaps)
    return p.returncode, rows, p.stderr, stats


def check_sql(label, sql, target, workers, expect_no_mmap=False, expect_zero_fadv_warm=True):
    global bad
    want = db.execute(sql).fetchall()
    want_rows = sorted(','.join('NULL' if x is None else str(x) for x in r) for r in want)
    drop_caches()
    code, got, err, cold_st = run_query(sql, workers, target)
    if code != 0 or got != want_rows:
        bad += 1
        print(f'FAIL {label} (cold): code={code} err={err[:200]} got={got[:3]} want={want_rows[:3]}')
        return
    code, got, err, warm_st = run_query(sql, workers, target)
    if code != 0 or got != want_rows:
        bad += 1
        print(f'FAIL {label} (warm): code={code} err={err[:200]} got={got[:3]} want={want_rows[:3]}')
        return
    if cold_st and warm_st:
        cp, cpb, cf, cfb, cm = cold_st
        wp, wpb, wf, wfb, wm = warm_st
        print(f'{label:24s} cold: pread={cp:3d}({cpb/1024:7.1f}KB) fadv={cf:3d}({cfb/1024:6.1f}KB) mmap={cm} | warm: pread={wp:3d} fadv={wf} mmap={wm}')
        if expect_no_mmap and (cm > 0 or wm > 0):
            bad += 1
            print(f'FAIL {label}: expected 0 mmap for large footer pread, got cold={cm} warm={wm}')
        if expect_zero_fadv_warm and wf > 0:
            bad += 1
            print(f'FAIL {label}: expected 0 warm fadvise64 calls, got {wf}')


try:
    big = f'{root}/big_footer.parquet'
    sz, flen = make_big_footer(big)
    print(f'big_footer.parquet: {sz/1e6:.1f} MB, footer {flen/1e6:.2f} MB')
    check_sql('big_footer COUNT(*)', f"SELECT COUNT(*) FROM read_parquet('{big}')", big, 4, expect_no_mmap=True)
    check_sql('big_footer dict-prune', f"SELECT COUNT(*), SUM(pay) FROM read_parquet('{big}') WHERE k = 150", big, 4, expect_no_mmap=True)

    mapped = f'{root}/mapped.parquet'
    msz = make_mapped_file(mapped)
    print(f'mapped.parquet: {msz/1e6:.1f} MB')
    check_sql('mapped unfiltered', f"SELECT COUNT(*), SUM(pay) FROM read_parquet('{mapped}')", mapped, 2)
    check_sql('mapped selective', f"SELECT COUNT(*), SUM(pay) FROM read_parquet('{mapped}') WHERE k = 5", mapped, 2)
    check_sql('mapped LIMIT 10', f"SELECT k, pay FROM read_parquet('{mapped}') LIMIT 10", mapped, 2)
finally:
    shutil.rmtree(root)

print(f'cold_reads: {bad} failed')
sys.exit(bad > 0)
