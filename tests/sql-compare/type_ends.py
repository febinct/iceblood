# ends.py BIN SEED N: what range joins on differences, CASE with a range and pivoted conditional aggregates do with columns of every type that hold
# the ends of their types, against DuckDB. A query that DuckDB refuses (mostly overflow of a difference) may also be answered here.
import csv, io, os, random, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
import duckdb

BIN, seed, N = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
R = random.Random(seed); C = R.choice; D = tempfile.TemporaryDirectory(prefix='iceblood-ends-'); T = D.name; db = duckdb.connect()
db.execute("SET threads = 2; SET TimeZone = 'UTC'")
WHOLE = {'i8': ('TINYINT', -2**7, 2**7 - 1), 'i16': ('SMALLINT', -2**15, 2**15 - 1), 'i32': ('INTEGER', -2**31, 2**31 - 1), 'i64': ('BIGINT', -2**63, 2**63 - 1), 'i128': ('HUGEINT', -2**100, 2**100),
         'u8': ('UTINYINT', 0, 2**8 - 1), 'u16': ('USMALLINT', 0, 2**16 - 1), 'u32': ('UINTEGER', 0, 2**32 - 1), 'u64': ('UBIGINT', 0, 2**64 - 1)}
DECIMALS = {'d4': (4, 1), 'd9': (9, 2), 'd18': (18, 0), 'd18s': (18, 6), 'd30': (30, 3)}
def columns(k, ends):
    """Mostly small numbers around 0 or around an end of the type, some nulls."""
    out = []
    for n, (name, (t, lo, hi)) in enumerate(WHOLE.items()):
        base = f"(hash(n, {n}, {k}) % 40)::HUGEINT"
        cases = [f"WHEN 0 THEN NULL"] + ([f"WHEN 1 THEN {hi}::HUGEINT - {base} % 9", f"WHEN 2 THEN {lo}::HUGEINT + {base} % 9"] if ends else [])
        out.append(f"(CASE hash(n, {n}, 7, {k}) % 6 {' '.join(cases)} ELSE {base} {'- 20' if lo < 0 else ''} END)::{t} {name}")
    for n, (name, (p, s)) in enumerate(DECIMALS.items()):
        most = 10**p - 1; t = f'DECIMAL({p}, {s})'; text = lambda v: f"{'-' if v < 0 else ''}{abs(v) // 10**s}.{str(abs(v) % 10**s).zfill(s)}"
        cases = ["WHEN 0 THEN NULL"] + ([f"WHEN 1 THEN '{text(most)}'::{t}", f"WHEN 2 THEN '{text(-most)}'::{t}", f"WHEN 3 THEN '{text(most - 3)}'::{t}"] if ends else [])
        out.append(f"CASE hash(n, 1{n}, 7, {k}) % 8 {' '.join(cases)} ELSE (((hash(n, 2{n}, {k}) % 400)::INTEGER - 200) / 10)::{t} END {name}")
    end = lambda a, b: f"WHEN 1 THEN {a} WHEN 2 THEN {b}" if ends else ''
    out += [f"CASE hash(n, 31, {k}) % 30 WHEN 0 THEN NULL {end(chr(39) + 'infinity' + chr(39) + '::DATE', chr(39) + '-infinity' + chr(39) + '::DATE')} ELSE DATE '1970-01-10' - (hash(n, 32, {k}) % 20)::INTEGER END dt",
            f"CASE hash(n, 33, {k}) % 30 WHEN 0 THEN NULL {end(chr(39) + 'infinity' + chr(39) + '::TIMESTAMP', chr(39) + '-infinity' + chr(39) + '::TIMESTAMP')} ELSE TIMESTAMP '1970-01-02' - to_microseconds((hash(n, 34, {k}) % 200000000000)::BIGINT) END ts",
            f"CASE WHEN hash(n, 35, {k}) % 20 = 0 THEN NULL ELSE TIMESTAMPTZ '1970-01-02 00:00:00+00' - to_seconds((hash(n, 36, {k}) % 200000)::BIGINT) END tz",
            f"CASE WHEN hash(n, 37, {k}) % 20 = 0 THEN NULL ELSE TIME '00:00:00' + to_seconds((hash(n, 38, {k}) % 86400)::BIGINT) END tm",
            f"CASE hash(n, 39, {k}) % 30 WHEN 0 THEN NULL WHEN 1 THEN 'nan' WHEN 2 THEN 'inf' WHEN 3 THEN '-inf' WHEN 4 THEN '1e300' WHEN 5 THEN '-1e300' WHEN 6 THEN '1e16' WHEN 7 THEN '1e-310' ELSE ((hash(n, 40, {k}) % 300)::INTEGER - 150)::VARCHAR END::DOUBLE / 7 f8",
            f"CASE hash(n, 41, {k}) % 30 WHEN 0 THEN NULL WHEN 1 THEN 'nan' WHEN 2 THEN 'inf' WHEN 3 THEN '-inf' WHEN 4 THEN '1e30' WHEN 5 THEN '117440519' ELSE ((hash(n, 42, {k}) % 300)::INTEGER - 150)::VARCHAR END::FLOAT / 7 f4",
            f"CASE WHEN hash(n, 43, {k}) % 9 = 0 THEN NULL ELSE to_minutes((hash(n, 44, {k}) % 5000)::INTEGER) + to_months((hash(n, 45, {k}) % 3)::INTEGER) END iv",
            f"CASE WHEN hash(n, 46, {k}) % 9 = 0 THEN NULL ELSE md5((hash(n, 47, {k}) % 50)::VARCHAR)::UUID END id", f"CASE WHEN hash(n, 48, {k}) % 9 = 0 THEN NULL ELSE hash(n, 49, {k}) % 2 = 0 END ok",
            f"CASE WHEN hash(n, 50, {k}) % 9 = 0 THEN NULL ELSE 'w' || hash(n, 51, {k}) % 7 END s", f"CASE WHEN hash(n, 52, {k}) % 9 = 0 THEN NULL ELSE [n % 3, n % 5] END li", f"CASE WHEN hash(n, 53, {k}) % 9 = 0 THEN NULL ELSE {{'p': n % 4, 'q': 'x' || n % 3}} END st"]
    return ', '.join(out)
SIZES = {'a': 300, 'b': 420, 'c': 3000, 'p': 1_100_000}
for k, (name, n) in enumerate(SIZES.items()):
    for ends in (True, False): db.execute(f"COPY (SELECT n, (hash(n, 90, {k}) % 6)::INTEGER g, (hash(n, 91, {k}) % 8)::INTEGER v, {columns(k, ends)} FROM range({n}) r(n)) TO '{T}/{name}{int(ends)}.parquet' (ROW_GROUP_SIZE 100000)")
OPS = ['<', '<=', '>', '>=', '=', '<', '<=']


def difference():
    kind = C(['whole'] * 4 + ['decimal'] * 3 + ['date', 'ts', 'tz', 'real', 'real', 'apart', 'mixed', 'cast'])
    a, b = C([('a', 'b'), ('b', 'a')]); sign = C(['-', '-', '-', '+'])
    if kind == 'whole':
        t = C(list(WHOLE)); return C([f'{a}.{t} {sign} {b}.{t}', f'{a}.{t} - {b}.{t} {C("+-") if t[0] == "i" else "-"} {R.randint(0, 9)}', f'({a}.{t} - {b}.{t})', f'{a}.{t}::BIGINT - {b}.{t}', f'{R.randint(0, 30)} - {a}.{t} {sign} {b}.{t}', f'{a}.{t} - {b}.g - {a}.g']), str(R.randint(-9, 30))
    if kind == 'mixed': return f'{a}.{C(list(WHOLE))} {sign} {b}.{C(list(WHOLE))}', C([str(R.randint(-9, 30)), f'{C("ab")}.g', f'{C("ab")}.i8'])
    if kind == 'cast': return f'({a}.{C(["i64", "i128", "i32"])} - {b}.{C(["i64", "i32"])})::{C(["INTEGER", "SMALLINT", "BIGINT"])}', str(R.randint(-9, 30))
    if kind == 'decimal':
        t, u = C(list(DECIMALS)), C(list(DECIMALS)); u = t if R.random() < .7 else u
        return C([f'{a}.{t} {sign} {b}.{u}', f'{a}.{t} - {b}.{u} + 1', f'{a}.{t} - {b}.{u} - 2.5', f'{a}.{t} - {b}.g']), C(['0', '1.25', '3', '-2.5', '0.0001', '12', f'{C("ab")}.g'])
    if kind == 'date': return f'{a}.dt - {b}.dt', str(R.randint(-4, 9))
    if kind == 'ts': return C([f'{a}.ts - {b}.ts', f'{a}.dt - {b}.ts', f'{a}.ts - {b}.dt']), C(["INTERVAL '1 hour'", "INTERVAL '0 seconds'", "INTERVAL '1 day'", "INTERVAL '-3 hours'", f'{C("ab")}.iv'])
    if kind == 'tz': return f'{a}.tz - {b}.tz', C(["INTERVAL '1 hour'", "INTERVAL '1 day'", "INTERVAL '-3 hours'"])
    if kind == 'apart': return f"{C(['date_diff', 'date_diff', 'date_sub'])}('{C(['day', 'hour', 'minute', 'second', 'week', 'month', 'millisecond', 'microsecond'])}', {a}.{C(['ts', 'dt', 'tz'])}, {b}.{C(['ts', 'dt', 'tz'])})", str(R.randint(-9, 100))
    t, u = C(['f8', 'f8', 'f4']), C(['f8', 'f4', 'i32', 'd9', 'i64']); return f'{a}.{t} - {b}.{u if R.random() < .4 else t}', C(['0::DOUBLE', '0.1::DOUBLE', '3::DOUBLE', '-2.5::DOUBLE', '1e-300', '0.5::FLOAT', '1', "'inf'::DOUBLE", "'nan'::DOUBLE", '1e305'])
def condition():
    d, c = difference(); p = R.random(); span = 'INTERVAL' in c or c.endswith('.iv')
    if p < .3 and not span: return f'abs({d}) {C(["<", "<=", "<", "<=", ">"])} {c}'
    if p < .4 and not span and '.' not in c: return f'{d} BETWEEN {c} AND {c} + 5'
    if p < .5: return f'{c} {C(OPS)} {d}'
    return f'{d} {C(OPS)} {c}'
def join(e):
    s, t = f"'{T}/{C('ab')}{e}.parquet'", f"'{T}/{C('abb')}{e}.parquet'"
    on = ' AND '.join([condition()] + C([[], [], ['a.g = b.g'], [condition()], ['a.i8 = b.i8', 'a.v < b.v']])); p = R.random()
    if p < .4: return f'SELECT {C(["count(*), sum(a.n), sum(b.n)", "a.g, count(*), min(b.n)", "b.g, count(*), max(a.n)"])} FROM {s} a {C(["JOIN", "JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"])} {t} b ON {on} GROUP BY ALL'
    if p < .5: return f'SELECT count(*), sum(a.n + b.n + c.n) FROM {s} a, {t} b, \'{T}/a{e}.parquet\' c WHERE {on} AND c.g = b.g AND c.n < 9'
    if p < .75: return f'SELECT a.n FROM {s} a WHERE {C(["", "NOT "])}EXISTS (FROM {t} b WHERE {on})'
    if p < .85: return f'SELECT a.n FROM {s} a WHERE a.g {C(["IN", "NOT IN"])} (SELECT b.g FROM {t} b WHERE {on})'
    return f'SELECT a.n, (SELECT {C(["count(*)", "max(b.n)", "sum(b.g)"])} FROM {t} b WHERE {on}) c FROM {s} a'


def constant(x):
    if x in WHOLE: _, lo, hi = WHOLE[x]; return str(C([lo, hi, lo + 3, hi - 3, 0, 5, R.randint(max(lo, -20), 20)]))
    if x in DECIMALS: p, s = DECIMALS[x]; return C(['0', '5', '1.5', '-2.25', '3.0000001', '9' * (p - s), '-' + '9' * (p - s)])
    return {'dt': lambda: C(["DATE '1970-01-01'", "DATE '1969-12-25'", "'infinity'::DATE", "'-infinity'::DATE", "TIMESTAMP '1970-01-01 12:00:00'"]), 'ts': lambda: C(["TIMESTAMP '1970-01-01'", "TIMESTAMP '1969-12-31 06:00:00'", "'infinity'::TIMESTAMP", "DATE '1970-01-01'"]),
            'tz': lambda: C(["TIMESTAMPTZ '1970-01-01 00:00:00+00'", "TIMESTAMPTZ '1969-12-31 12:00:00+00'"]), 'tm': lambda: C(["TIME '12:00:00'", "TIME '00:00:00'", "TIME '23:59:59'"]), 'f8': lambda: C(['0', '3', '-2.5', "'nan'::DOUBLE", "'inf'::DOUBLE"]), 'f4': lambda: C(['0', '3', "'nan'::FLOAT"])}[x]()
TESTED = list(WHOLE) + list(DECIMALS) + ['dt', 'ts', 'tz', 'tm', 'f8', 'f4']
def tested():
    x = C(TESTED); one = lambda: C([f'{x} {C(["<", "<=", ">", ">=", "=", "<>"])} {constant(x)}', f'{constant(x)} {C(["<", "<=", ">", ">="])} {x}'])
    return C([one, lambda: f'{one()} AND {one()}', lambda: f'{x} BETWEEN {constant(x)} AND {constant(x)}', lambda: f'{one()} AND ok', lambda: f'{one()} AND s = \'w1\' AND {one()}', lambda: f'NOT ({one()} AND {one()})', lambda: f'{one()} IS TRUE'])()
BRANCH = [[t, C([t, '0', '1'])] for t in WHOLE] + [['d4', 'd9', '0'], ['d18', '0'], ['d30', 'd9'], ['i64', 'i128'], ['i32', 'f8'], ['u64', 'i64'], ['dt'], ['ts', 'dt'], ['tz'], ['tm'], ['f8', '0'], ['f4', 'f8'], ['iv', "INTERVAL '1 day'"], ['id', 'uuid()::VARCHAR::UUID IS NULL'], ['ok', 'NOT ok', 'true', 'i32 > 3'], ['s', 's || i32', "'none'"], ['li', '[7]'], ['st'], ['encode(s)'], ['[i64]', '[n]'], ["TRY_CAST(s AS INTEGER)", 'i32']]
def case():
    t = C(BRANCH); t = ['id'] if t[0] == 'id' else t
    return f"CASE WHEN {tested()} THEN {C(t)} {C(['', 'ELSE NULL ', f'ELSE {C(t)} ', f'ELSE {C(t)} '])}END", t[0]
def cases(e):
    made = [case() for _ in range(C([1, 2, 4]))]; t = f"'{T}/c{e}.parquet'"; p = R.random()
    if p < .45: return f'SELECT n, {", ".join(f"{c} c{i}" for i, (c, _) in enumerate(made))} FROM {t}'
    if p < .6: return f'SELECT n FROM {t} WHERE {made[0][0]} IS {C(["", "NOT "])}NULL'
    if p < .7: return f'SELECT {made[0][0]} k, count(*), sum(n) FROM {t} GROUP BY 1'
    if p < .8: return f'SELECT n, list_transform([i32, g, NULL], lambda y: CASE WHEN y {C(["<", ">=", "="])} {R.randint(-5, 9)} THEN y ELSE {C(["g", "NULL", "-1"])} END) l FROM {t}'
    return f'SELECT {C(["g", "s", "n % 700"])} k, {", ".join(f"{C(["min", "max", "count", "count"]) if b not in ("li", "st", "[i64]", "ok") else "count"}({c}) c{i}" for i, (c, b) in enumerate(made))} FROM {t} GROUP BY 1'


def pivot(e):
    on, values = C([('v', [str(i) for i in range(7)]), ('s', [f"'w{i}'" for i in range(7)] + ["'none'"]), ('i8', [str(i) for i in range(-3, 6)]), ('dt', [f"DATE '1970-01-0{i}'" for i in range(1, 8)]), ('u8', [str(i) for i in range(1, 8)]), ('u64', [str(i) for i in range(1, 7)])])
    out = []
    for x in R.sample([t for t in TESTED if t not in ('f8', 'f4', on)] + ['f8', 'iv', 'id', 'ok', 's'], C([1, 1, 2])):
        kinds = ['min', 'max', 'count'] + (['sum', 'avg', 'sum', 'avg'] if x in WHOLE or x in DECIMALS else []); kind = C(kinds); kind = 'count' if x == 'ok' else kind
        zero = C(['', '', 'ELSE NULL ', 'ELSE 0 ']) if x in WHOLE or x in DECIMALS else ''; more = C(['', '', ' AND ok', ' AND i32 > 0', ' AND li IS NOT NULL', f' AND {x} IS NOT NULL', ' AND d9 BETWEEN -5 AND 9'])
        for v in R.sample(values, R.randint(4, len(values))): out.append(f'{kind}({x}) FILTER (WHERE {on} = {v}{more})' if zero == '' and seed % 2 else f'{kind}(CASE WHEN {on} = {v}{more} THEN {x} {zero}END)')
    out += R.sample(['count(*)', 'sum(i32)', 'max(d30)', 'avg(d9)', 'bool_or(ok)'], C([0, 0, 1])); keys = C([[], ['g'], ['g'], ['ok'], ['n % 300'], ['g', 'ok'], ['s'] if on != 's' else ['g']])
    where = C(['', '', f' WHERE {tested()}', ' WHERE n < 0', ' WHERE n > 500000'])
    return f'SELECT {", ".join(keys + [f"{o} o{i}" for i, o in enumerate(out)])} FROM \'{T}/p{e}.parquet\'{where}{" GROUP BY " + ", ".join(keys) if keys else ""}{C(["", "", f" HAVING {out[0]} IS NOT NULL"])}'


def norm(v):
    v = str(v)
    try: return '%.9g' % float(v) if any(c in v for c in '.en') and ':' not in v and '-' not in v[1:].replace('e-', '') else v
    except ValueError: return v
def ours(q, *more):
    try: p = subprocess.run([BIN, '--no-init', '--mode', 'csv', *more, "SET TimeZone = 'UTC'; " + q], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired: return 1, [], 'no answer in 120 s'
    return p.returncode, sorted([norm(v) for v in (g or [''])] for g in list(csv.reader(io.StringIO(p.stdout)))[1:]), p.stderr[-300:]


bad = refused = more = 0
# Parquet has no HUGEINT, DuckDB writes it as DOUBLE.
queries = [f'SELECT COLUMNS(*)::VARCHAR FROM ({f(C([0, 0, 1]))}) z'.replace('i128', 'i128::HUGEINT') for f in [C([join] * 5 + [cases] * 4 + [pivot]) for _ in range(N)]]
with ThreadPoolExecutor(3) as pool:
    for q, (code, got, err) in zip(queries, pool.map(lambda q: ours(q, *C([[], [], ['--workers', '1'], ['--workers', '7']])), queries)):
        try: want = sorted(['NULL' if v is None else norm(v) for v in r] for r in db.execute(q).fetchall())
        except duckdb.Error as e:
            refused += 1; more += code == 0
            if '-v' in sys.argv: print('REFUSED', code, str(e)[:160].replace('\n', ' '), '|', err[:100], '|', q.replace(T, 'T'))
            continue
        if code or got != want:
            bad += 1; print('BAD', q.replace(T, 'T'), err, [x for x in zip(got, want) if x[0] != x[1]][:2], len(got), len(want), flush=True)
            if '-k' in sys.argv: print('   without the new rewrites:', ours(q, '--without', 'pivot')[1] == want, ours(q, '--without', 'range_joins')[1] == want)
print(f'{seed}: {N} queries, {bad} bad, {refused} refused by DuckDB, {more} of them answered')
sys.exit(bad > 0)
