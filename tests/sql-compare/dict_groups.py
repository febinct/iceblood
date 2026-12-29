"""dict_groups.py BIN SEED N [ROWS]: filters that the dictionaries of most row groups rule out though their bounds don't, before groupings by texts,
DISTINCT, ORDER BY LIMIT n, joins and totals, against DuckDB. Each row group has few values of its own, spread over the same span, with NULL, NaN, -0.0,
empty texts and texts that differ in their last byte; dictionaries end in plain pages, or the footer lacks encoding_stats, with a wrong list of encodings too. A process runs each query three times
in random order, so that pages and dictionaries come from the file, from the page cache, or from a check before. Run it with a build of tiny.sh too, ROWS 3000.
With S3SIM=PROGRAM, the program of apps/s3sim, iceblood reads the files from its store."""
import atexit, csv, io, os, random, struct, subprocess, sys, tempfile
from collections import Counter
import duckdb, pyarrow.parquet as pq
from text_ends import store
from thrift import Thrift, written

BIN, SEED, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3]); ROWS = int(sys.argv[4]) if len(sys.argv) > 4 else 60_000
COLS = {'a': 'INTEGER', 'b': 'BIGINT', 'p': 'VARCHAR', 'q': 'VARCHAR', 'd': 'DATE', 'm': 'DECIMAL(12,2)', 'w': 'DECIMAL(30,3)', 'x': 'DOUBLE', 'f': 'FLOAT', 't': 'TIMESTAMP', 'z': 'BLOB'}

def made(R, k, n):
    """The columns of a row group from numbers of its own."""
    C = R.choice; few = C([1, 2, 5, 40, 3000]); wide = C([60, 1000, 100_000])
    # Which of `few` numbers a row has, then the number, out of `wide`, that this row group has for it.
    num = lambda j: f'(hash(hash({C(["i", "i", f"i // {C([3, 100, 1500])}"])}, {j}) % {few}, {k * 31 + j}) % {wide})'
    nul = lambda e, j: f'case when hash(i, {j + 50}) % 100 < {C([0, 0, 5, 60, 100])} then null else {e} end'
    text = lambda j: C([f"'k' || {num(j)}", f"repeat('same start ', {C([1, 9])}) || {num(j)}", f"case when hash(i, {j}) % 10 < {C([1, 8])} then '' else 'é' || {num(j)} end", f"chr(({num(j)} % 500 + 32)::int)"])
    real = lambda j: f"case {num(j)} % {C([7, 900])} when 0 then 'nan'::double when 1 then -0.0::double when 2 then 0.0::double when 3 then '-inf'::double else {num(j)} / 4.0 end"
    e = {'a': f'({num(1)}::int - 30)', 'b': f'({num(2)}::bigint * {C([1, 10 ** 12])} - 7)', 'p': text(3), 'q': text(4), 'd': f"date '1969-12-20' + {num(5)}::int", 'm': f'{num(6)}::decimal(12,2) / 4', 'w': f'({num(7)}::decimal(30,3) * 100000000000000000000 / 8)::decimal(30,3)',
         'x': real(8), 'f': f'({real(9)})::float', 't': f"timestamp '1969-12-31' + to_seconds({num(10)}::bigint)", 'z': f"encode({text(11)})"}
    return f"select i::bigint i, {', '.join(f'({nul(v, j)})::{COLS[c]} {c}' for j, (c, v) in enumerate(e.items()))} from range({k * 100_000}, {k * 100_000 + n}) r(i)"

def write(R, db, path, at):
    C = R.choice; parts = C([1, 3, 12]); n = max(1, C([ROWS, ROWS // 5]) // parts); group = [at + k for k in range(parts)]
    t = db.sql(' union all '.join(f'({made(R, k, n)})' for k in group) + ' order by i').to_arrow_table()
    if R.random() < .2: db.register('part', t); db.execute(f"copy part to '{path}' (format parquet, row_group_size 2048, compression {C(['zstd', 'snappy', 'uncompressed'])})")
    else: pq.write_table(t, path, row_group_size=n, compression=C(['zstd', 'snappy', 'lz4', 'none']), data_page_size=C([200, 20_000, 2 ** 20]), dictionary_pagesize_limit=C([300, 300, 30_000, 2 ** 20]), data_page_version=C(['1.0', '2.0']),
                         use_dictionary=C([True, True, True, ['a', 'p', 'd']]), write_statistics=C([True, True, False]), write_page_index=C([True, False]), write_batch_size=C([50, 1024]), store_decimal_as_integer=C([True, False]))
    if R.random() < .5:
        b = open(path, 'rb').read(); k = struct.unpack('<I', b[-8:-4])[0]; m = Thrift(b[-8 - k:-8]).value(12)
        for g in m[4][1][1]:
            for c in g[1][1][1]:
                if R.random() < .6:
                    # Without counts of pages, the old name of a dictionary's encoding says that all pages use it, which may be wrong.
                    md = c[3][1]; md.pop(13, None)
                    if R.random() < .5: md[2][1][1][:] = [4, 6]
        f = written(12, m); open(path, 'wb').write(b[:-8 - k] + f + struct.pack('<I', len(f)) + b'PAR1')

def query(R, db, src, real):
    C = R.choice; some = [c for c in COLS]
    def lit(c):
        if R.random() < .1: return {'p': "''", 'q': "'k'", 'x': C(["'nan'::double", '-0.0', '0.0']), 'f': C(["'nan'::float", '0.0'])}.get(c, 'null')
        r = db.execute(f'select {c}::varchar from {real} where {c} is not null using sample 1 rows (reservoir, {R.randrange(10 ** 6)})').fetchone(); v = r[0] if r else '1970-01-01' if c in 'dt' else '1'
        return "'" + v.replace("'", "''") + f"'::{COLS[c]}"
    def one():
        c = C(some + ['p', 'q', 'a', 'b']); how = C(['=', '=', '=', 'in', 'in', '<>', 'not in', 'null or', 'null', 'less', 'between', 'or', 'like', 'same', 'fn', 'join'])
        if how in ('=', '<>'): return f'{c} {how} {lit(c)}'
        if how in ('in', 'not in'): return f"{c} {how} ({', '.join(lit(c) for _ in range(C([2, 3, 9])))})"
        if how == 'null or': return f'({c} is null or {c} = {lit(c)})'
        if how == 'null': return f'{c} is {C(["", "not "])}null'
        if how == 'less': return f'{c} {C(["<", ">=", ">"])} {lit(c)}'
        if how == 'between': a, z = lit(c), lit(c); return f'{c} between least({a}, {z}) and greatest({a}, {z})'
        if how == 'or': o = C(some); return f'({c} = {lit(c)} or {o} = {lit(o)})'
        if how == 'same': return f'{c} is {C(["", "not "])}distinct from {lit(c)}'
        if how == 'like' or how == 'fn' and c in 'pq': c = C('pq'); return C([f"{c} like '%{R.randrange(100)}'", f"starts_with({c}, 'k{R.randrange(10)}')", f"length({c}) = {C([0, 2, 3])}", f"{c} ilike 'K1%'", f"upper({c}) = upper({lit(c)})"])
        if how == 'fn' and c == 'd': return f'month(d) = {C([1, 2, 12])}'
        if how == 'fn' and c in 'ab': return f'{c} % {C([7, 100])} = 3'
        return f'{c} in (select {c} from {src} where i % {C([997, 20011])} = {R.randrange(5)})'
    w = [one() for _ in range(C([1, 1, 2, 2, 3]))] + C([[], [], ["p <> ''"], ["q <> ''"], ["p <> ''", "q <> ''"]]); R.shuffle(w); where = ' and '.join(w); k = C(['p', 'q', 'q', 'p, q', 'a, p', 'q, d', 'b, q', 'a, b', 'd', 'x', 'm, p', 'z'])
    names = k.split(', '); by = ', '.join(names); aggs = C(['', ', count(distinct q)', ', count(distinct p), count(distinct a)', ', sum(i)', ', max(q), min(p)', ', sum(m), count(b)', ', max(t), min(d)'])
    top = f" order by {C(['c desc, ', 'c, ', ''])}{', '.join(f'{x} {C(['', 'desc '])}nulls {C(['first', 'last'])}' for x in names)} limit {C([1, 10, 300])}"
    o = R.sample(some, C([1, 1, 2])); order = ', '.join(f"{x} {C(['', 'desc '])}nulls {C(['first', 'last'])}" for x in o)
    return C([lambda: (f'select {k}, count(*) c{aggs} from {src} where {where} group by {by}', False), lambda: (f'select {k}, count(*) c{aggs} from {src} where {where} group by {by}{top}', True), lambda: (f'select {k}, count(*) c{aggs} from {src} where {where} group by {by}{top}', True),
        lambda: (f'select distinct {k} from {src} where {where}', False), lambda: (f'select count(*) c, count(distinct p), count(distinct q), max(p), min(q), sum(i), min(d), max(t), min(b), max(m) from {src} where {where}', False),
        lambda: (f'select i, {C(["p, q", "a, x, w", "*"])} from {src} where {where} order by {order}, i limit {C([1, 7, 500])}'.replace('i, *', '*'), True), lambda: (f'select {", ".join(o)} from {src} where {where} order by {order} limit {C([1, 5, 50])}', True),
        lambda: (f'select i, p, q from {src} where {where} and i % 3 = 0', False), lambda: (f'select g.q, count(*), min(r.i) from {src} r join (select q, max(p) p from {src} where {where} group by q) g on r.q = g.q where r.a < 5 group by g.q', False)])()

def norm(v):
    if v in ('NULL', None): return 'NULL'
    try: x = float(v); return 'nan' if x != x else '%.7g' % (x + 0.0) if ('.' in v or 'e' in v) and len(v) < 25 else v
    except ValueError: return v

if __name__ == '__main__':
    bad = runs = refused = 0; sim = None; ROOT = tempfile.TemporaryDirectory(prefix='dict-groups-')
    if os.environ.get('S3SIM'): sim = store(os.environ['S3SIM'], ROOT.name); atexit.register(sim.kill)
    for s in range(SEED, SEED + N):
        with tempfile.TemporaryDirectory(prefix='r', dir=ROOT.name) as D:
            R = random.Random(s); C = R.choice; db = duckdb.connect(config={'threads': 2}); files = C([1, 2, 6])
            for f in range(files): write(R, db, f'{D}/{f}.parquet', f * 12)
            src = f"'{D}/*.parquet'"; db.execute(f'create table t as from {src}'); qs = []
            while len(qs) < 6:
                q, o = query(R, db, src, 't')
                try: qs.append((q, o, [tuple(norm(v) for v in r) for r in db.execute(f"select columns(*)::varchar from ({q}) y".replace(src, 't')).fetchall()]))
                except duckdb.Error as e: refused += 1; print('refused', str(e)[:200], q[:300]) if refused < 3 else None
            turns = [j for _ in range(3) for j in R.sample(range(6), 6)]
            sql = ';'.join(f"select columns(*)::varchar from ({qs[j][0]}) y; select '=={j}' as mark" for j in turns)
            if sim: sql = sql.replace(ROOT.name, 's3:/')
            for w in (1, C([2, 4, 16])):
                how = ['--workers', str(w), '--cache-memory', C(['0', '3', '500', '500']), '--memory', C(['150', '2000', '2000'])]
                p = subprocess.run([BIN, '--no-init', '--mode', 'csv', *how, sql], capture_output=True, timeout=300); got, at = [], 0
                for r in csv.reader(io.StringIO(p.stdout.decode(errors='replace'), newline='')):
                    if len(r) == 1 and r[0].startswith('==') and r[0][2:].isdigit():
                        q, o, want = qs[turns[at]]; mine = [tuple(norm(v) for v in x) for x in got if x != ['mark']][1:]; at += 1; runs += 1; got = []
                        if mine != want if o else Counter(mine) != Counter(want):
                            bad += 1; print('BAD seed', s, how, 'turn', at, q, len(mine), len(want), *(ascii(list((Counter(a) - Counter(b)).items())[:3])[:400] for a, b in ((mine, want), (want, mine))), sep='\n  ', flush=True)
                    else: got.append(r or [''])
                if p.returncode or at != len(turns): bad += 1; print('BAD seed', s, how, 'ended after', at, 'of', len(turns), qs[turns[min(at, len(turns) - 1)]][0], p.stderr.decode()[-500:], sep='\n  ', flush=True)
    print(f'{SEED}: {N} rounds, {runs} answers, {bad} bad, {refused} refused by DuckDB'); sys.exit(bad > 0)
