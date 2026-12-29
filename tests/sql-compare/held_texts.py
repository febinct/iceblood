# held_texts.py BIN SEED N: the first groups by long texts (single, multi-key, and CASE/COALESCE keys), against DuckDB, over files whose pages
# are in the page cache by the third repeat. Then the groups own those pages, and their keys are places in them. Each repeat has to answer alike,
# whoever took which page before.
import json, os, random, subprocess, sys, tempfile, time, duckdb, pyarrow.parquet as pq

BIN, seed, N = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
R = random.Random(seed)
db = duckdb.connect()
home = tempfile.mkdtemp()
REPEATS = 5
FILES = []
for f in range(7):
    path = os.path.join(home, f't{f}.parquet')
    rows = R.choice([60_000, 250_000, 400_000])
    # Few rows repeat a text, most do, or a few texts have many of the rows.
    key = R.choice([f'hash(i) % {rows}', f'hash(i) % {rows * 4}', f'hash(i) % {rows // 9}', f'case when hash(i) % 5 = 0 then hash(i + 1) % 40 else i end', 'i'])
    key2 = R.choice([f'hash(i + 3) % {rows}', f'hash(i + 3) % {rows // 7}', f'case when hash(i) % 4 = 0 then hash(i + 2) % 30 else i end'])
    pad = R.choice([0, 20, 90, 700 if rows < 100_000 else 200])
    # Long texts that come again after many others: a worker looks for them among all from some point on.
    if f == 4: rows, key, key2, pad = 400_000, 'hash(i) % 100000', 'hash(i + 3) % 80000', 900
    # Uncompressed and V2 files must stay on the copy path without crashing or misreading.
    codec = 'NONE' if f == 5 else R.choice(['zstd', 'snappy', 'lz4'])
    ver = '2.0' if f == 6 else '1.0'
    text = f"""case when hash(i * 7) % 100 < {R.choice([0, 0, 3])} then null when hash(i * 11) % 100 < {R.choice([0, 2, 50])} then ''
        else '{R.choice(['http://', 'é', ''])}' || ({key}) || repeat('x', (hash({key} + 1) % {pad + 1})::int) end"""
    ref = f"""case when hash(i * 13) % 100 < {R.choice([0, 3, 10])} then null when hash(i * 17) % 100 < {R.choice([2, 10, 40])} then ''
        when hash(i * 19) % 100 < 5 then 'hit'
        else 'ref/' || ({key2}) || repeat('y', (hash({key2} + 5) % {pad + 1})::int) end"""
    pq.write_table(db.sql(f"select i::bigint i, {text} s, {ref} r, (hash(i) % 1000)::int v, (hash(i) % 7)::int k, md5(i::varchar) u from range({rows}) r(i)").to_arrow_table(), path,
        compression=codec, use_dictionary=False if f in (5, 6) else R.choice([False, False, ['k', 's'], ['k', 'r']]), data_page_version=ver, data_page_size=R.choice([70_000, 300_000, 1 << 20]), row_group_size=R.choice([50_000, 100_000, rows]))
    FILES.append(f"'{path}'")
# Also scan multiple files at once so held pages from different files keep distinct identities.
FILES.append(f"'{home}/t[0-2].parquet'")
# A file that changed less than two seconds ago isn't cached.
time.sleep(2.2)

CASE_EXPRS = [
    "case when k = 0 then r else '' end",
    "case when k < 2 then r when k = 3 then 'hit' else null end",
    "case when k < 4 then r end",
    "case when k = 0 then '' when k = 1 then 'hit' else r end",
    "coalesce(r, '')",
    "coalesce(r, 'hit')",
]

ok = bad = 0
for _ in range(N):
    file, by = R.choice(FILES), R.choice(['c', 'c', 't'])
    where = R.choice(['', '', '', " where s <> ''", ' where k < 3', ' where v < 20', ' where i % 1000 < 700', f' where i > {R.randrange(60_000)}'])
    shape = R.choice(['one', 'one', 'two', 'three', 'case', 'case_q39', 'mixed'])
    if shape == 'one':
        key = R.choice(['s', 's', 's', 'u'])
        k_cols = [(key, 'k0')]
        extra_sel = R.choice(['', '1 one, '])
    elif shape == 'two':
        k_cols = [('s', 'k0'), (R.choice(['r', 'u']), 'k1')]
        extra_sel = ''
    elif shape == 'three':
        k_cols = [('s', 'k0'), ('r', 'k1'), ('u', 'k2')]
        extra_sel = ''
    elif shape == 'case':
        k_cols = [(R.choice(CASE_EXPRS), 'k0')]
        extra_sel = ''
    elif shape == 'case_q39':
        k_cols = [('k', 'k0'), (R.choice(CASE_EXPRS), 'k1'), ('s', 'k2')]
        extra_sel = ''
    else:
        # Held key(s) alongside a computed copied expression.
        k_cols = [(R.choice(CASE_EXPRS), 'k0'), ('s', 'k1'), ('lower(u)', 'k2')]
        extra_sel = ''
    sel_keys = ', '.join(f'{e} as {a}' for e, a in k_cols)
    grp_keys = ', '.join(a for _, a in k_cols)
    groups = f"select {extra_sel}{sel_keys}, count(*) c, sum(v) t{R.choice(['', ', max(i) m', ', min(u) m'])} from {file}{where} group by {grp_keys}"
    tie_break = R.choice(['', '', ', ' + ', '.join(f'{a} nulls last' for _, a in k_cols)])
    lim = R.choice([1, 10, 10, 500])
    off = R.choice(['', '', '', ' offset 20'])
    q = groups + R.choice([f' having count(*) > {R.choice([1, 3])}', '', '', '']) + f' order by {by} desc nulls last{tie_break} limit {lim}{off}'
    more = [*R.choice([[], [], ['--workers', '1'], ['--workers', '7'], ['--memory', '40'], ['--memory', '80'], ['--memory', '150'], ['--memory', '600']]), '--cache-memory', R.choice(['0', '0', '20', '400', '400'])]
    clean = lambda rows: [tuple(None if v is None else str(v) for v in r) for r in rows]
    want = clean(db.execute(q).fetchall())
    p = subprocess.run([BIN, '--no-init', '--mode', 'jsonlines', *more, ';\n'.join([q] * REPEATS)], capture_output=True, text=True)
    lines = [tuple(None if v is None else str(v) for v in json.loads(l).values()) for l in p.stdout.splitlines() if l.strip()]
    each = len(want)
    said = [lines[k * each:(k + 1) * each] for k in range(REPEATS)]
    at = 1 if extra_sel else 0
    nk = len(k_cols)
    col = at + nk + (0 if by == 'c' else 1)
    ties = not tie_break
    # Any of the groups that tie for the last places will do, and NULL must never be confused with ''.
    def right(got):
        if got == want or not ties: return got == want
        if [r[col] for r in got] != [r[col] for r in want] or len(set(r[at:at + nk] for r in got)) != len(got): return False
        db.execute('create or replace temp table got (' + ', '.join(f'g{j} varchar' for j in range(nk)) + ')')
        db.executemany('insert into got values (' + ', '.join(['?'] * nk) + ')', [r[at:at + nk] for r in got])
        cond = ' and '.join(f"cast({k_cols[j][1]} as varchar) is not distinct from got.g{j}" for j in range(nk))
        full = set(clean(db.execute(f"select g.* from ({groups}) g where exists (select 1 from got where {cond})").fetchall()))
        return all(r in full for r in got)
    wrong = [k for k in range(REPEATS) if not right(said[k])]
    if p.returncode or len(lines) != REPEATS * each or wrong:
        bad += 1
        print('BAD', more, q.replace(home, ''), '' if p.returncode == 0 else p.stderr[-300:], len(lines), REPEATS * each, wrong, next(((a, b) for a, b in zip(said[wrong[0]], want) if a != b), '') if wrong else '', flush=True)
    else: ok += 1

# Deterministic check: errors in a CASE condition on a held key must still fail, and short-circuited ones must still succeed.
err_q = f"select case when 1 // k > 0 then r else '' end as src, s, count(*) c from {FILES[0]} group by src, s order by c desc limit 5"
pe = subprocess.run([BIN, '--no-init', '--mode', 'jsonlines', '--cache-memory', '400', err_q], capture_output=True, text=True)
if pe.returncode == 0:
    bad += 1
    print('BAD expected division-by-zero error in CASE condition', err_q, flush=True)
else:
    ok += 1

safe_q = f"select case when k > 0 and 1 // k > 0 then r else '' end as src, s, count(*) c from {FILES[0]} group by src, s order by c desc nulls last, src nulls last, s nulls last limit 10"
want_safe = [tuple(None if v is None else str(v) for v in r) for r in db.execute(safe_q).fetchall()]
ps = subprocess.run([BIN, '--no-init', '--mode', 'jsonlines', '--cache-memory', '400', ';\n'.join([safe_q] * 3)], capture_output=True, text=True)
lines_s = [tuple(None if v is None else str(v) for v in json.loads(l).values()) for l in ps.stdout.splitlines() if l.strip()]
each_s = len(want_safe)
said_s = [lines_s[k * each_s:(k + 1) * each_s] for k in range(3)]
if ps.returncode or len(lines_s) != 3 * each_s or any(x != want_safe for x in said_s):
    bad += 1
    print('BAD short-circuit CASE condition', ps.stderr[-300:], flush=True)
else:
    ok += 1

print(seed, 'ok', ok, 'bad', bad)
sys.exit(bad > 0)
