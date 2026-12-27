# positional.py BIN SEED N: POSITIONAL joins of tables, Iceberg tables with inserts/deletes, ordered queries, WITH queries, VALUES and lists, against DuckDB.
from place import TESTS
import atexit, csv, io, os, random, re, shutil, subprocess, sys, tempfile, duckdb

BIN, seed, N = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
R = random.Random(seed)
db = duckdb.connect()
LAKE = f'{TESTS}/fuzz/lake'

# Build Iceberg tables with multiple inserts and deletes (and one emptied by deletes), mirrored in DuckDB.
ICE_DIR = tempfile.mkdtemp(prefix='iceblood-pos-')
atexit.register(lambda: shutil.rmtree(ICE_DIR, ignore_errors=True))
ice_steps = []
for name, base_n, del1, ins_off, ins_n, del2 in (
    ('ice_a', 24, 'id % 5 = 0', 100, 10, 'id % 7 = 2'),
    ('ice_b', 15, 'id % 3 = 1', 200, 12, 'id % 4 = 0'),
    ('ice_empty', 8, 'id >= 0', 300, 4, 'id >= 0'),
):
    create = f"CREATE TABLE {name} AS SELECT i::BIGINT AS id, 'v' || (i % 4) AS s, (i % 5)::BIGINT AS m, (i % 3)::BIGINT AS g FROM range({base_n}) t(i) ORDER BY i"
    d1 = f"DELETE FROM {name} WHERE {del1}"
    ins = f"INSERT INTO {name} SELECT (i + {ins_off})::BIGINT AS id, 'n' || (i % 3) AS s, (i % 7)::BIGINT AS m, (i % 2)::BIGINT AS g FROM range({ins_n}) t(i) ORDER BY i"
    d2 = f"DELETE FROM {name} WHERE {del2}"
    for stmt in (create, d1, ins, d2):
        db.execute(stmt)
        ice_steps.append(stmt)
subprocess.run([BIN, '--no-init', '--folder', ICE_DIR, ';\n'.join(ice_steps)], check=True, capture_output=True)


def side(i):
    n = f's{i}'
    t = f"'{LAKE}/{R.choice(['t1', 't2', 't3'])}.parquet'"
    where = R.choice(['', '', ' where g < 3', ' where id % 3 = 0', " where s <> 'b'", ' where id < -999'])
    way = R.randrange(11)
    if way == 0: return f'{t} {n}'
    if way == 1: return f'(select id, s, m from {t}{where}) {n}'
    if way == 2: return f'(select id, m from {t}{where} order by {R.choice(["m desc, id", "s, id", "id"])}{R.choice(["", " limit 9", " limit 5 offset 3", " limit 0"])}) {n}'
    if way == 3: return f'{R.choice("pq")} {n}'
    if way == 4: return '(values ' + ', '.join(f'({R.choice(["null", "1", "7", "9"])})' for _ in range(R.randrange(1, 6))) + f') {n}(id)'
    if way == 5: return f'range({R.choice([0, 0, 1, 3, 5, 11, 20])}) {n}(id)'
    if way == 6: return f'{R.choice(["ice_a", "ice_b", "ice_empty"])} {n}'
    if way == 7: return f'(select id, s, m from {R.choice(["ice_a", "ice_b", "ice_empty"])}{where}) {n}'
    if way == 8: return f"(select g as id, count(*) as m from {t}{where} group by g order by g) {n}"
    if way == 9: return f"(select unnest([{', '.join(R.choice(['null', '2', '4', '8']) for _ in range(R.randrange(0, 6)))}])::bigint as id) {n}"
    return f'(select id from {t} where false) {n}'


def query():
    k = R.choice([2, 2, 3])
    q = f"with p as (select * from '{LAKE}/t1.parquet' where g > 0), q as (select id + 1 id, s from '{LAKE}/t3.parquet') "
    frm = ' positional join '.join(side(i) for i in range(k))
    kind = R.randrange(10)
    if kind == 0:
        # Plain count(*) over unfiltered positional join (and chains of 3).
        return f'{q}select count(*) from {frm}'
    if kind == 1:
        # Unread side(s): only one side (or outer two of a chain of 3, or a constant) is read.
        if k == 3 and R.random() < 0.5:
            return f'{q}select s0.id, s2.id from {frm}'
        pick = R.choice([f's0.id', f's{k - 1}.id', f'coalesce(s0.id, -1)', '1'])
        return f'{q}select {pick} from {frm}'
    if kind == 2:
        # Aggregates of one side only (+ count(*)).
        one = R.randrange(k)
        return f'{q}select count(*), count(s{one}.id), sum(s{one}.id), count(coalesce(s{one}.id, -1)) from {frm}'
    if kind == 3:
        # LIMIT / OFFSET without ORDER BY (deterministic because all sides have deterministic order).
        lim = R.choice([0, 1, 3, 5, 12, 30])
        off = R.choice(['', ' offset 0', ' offset 2', ' offset 7', ' offset 25'])
        cols = R.choice(['s0.id, s1.id', 's0.id', f's{k - 1}.id', ', '.join(f's{i}.id' for i in range(k))])
        return f'{q}select {cols} from {frm} limit {lim}{off}'
    if kind == 4:
        # Filter above the join (including null-preserving filters like IS NULL) with optional LIMIT or count(*).
        pred = R.choice([
            's0.id is null',
            's1.id is null',
            's0.id is null or s1.id is null',
            's0.id > 2',
            f's0.id {R.choice(["=", "<>", "<"])} s1.id',
        ])
        if R.random() < 0.5:
            return f'{q}select count(*), count(s0.id) from {frm} where {pred}'
        lim = R.choice(['', ' limit 4', ' limit 5 offset 2'])
        return f'{q}select s0.id, s1.id from {frm} where {pred}{lim}'
    if kind == 5:
        # ORDER BY + LIMIT (must not push limit in place order).
        lim = R.choice([1, 4, 10])
        off = R.choice(['', ' offset 2'])
        order_cols = ', '.join(f's{i}.id' for i in range(k))
        return f'{q}select {order_cols} from {frm} order by s0.id desc nulls last, {order_cols} limit {lim}{off}'
    where = f' where s0.id {R.choice(["=", "<>", "<"])} s1.id' if R.random() < 0.3 else ''
    if R.random() < 0.35:
        return f"{q}select count(*), {', '.join(f'count(s{i}.id), sum(s{i}.id)' for i in range(k))}, sum(s0.id * s1.id) from {frm}{where}"
    return f'{q}select {R.choice(["*", "s0.id, s1.id"])} from {frm}{where}'


def norm(v):
    if v is None or v in ('NULL', ''): return 'NULL'
    if isinstance(v, bool): return str(v).lower()
    try: return '%.9g' % float(v)
    except (ValueError, TypeError): return re.sub(r'(:\d\d\.\d*?)0+$', r'\1', str(v))


ok = bad = skipped = 0
for _ in range(N):
    q = query()
    try: want = sorted([norm(v) for v in r] for r in db.execute(q).fetchall())
    except duckdb.Error: skipped += 1; continue
    p = subprocess.run([BIN, '--no-init', '--folder', ICE_DIR, *os.environ.get('OPTS', '').split(), q], capture_output=True, text=True)
    got = sorted([norm(v) for v in r] for r in list(csv.reader(io.StringIO(p.stdout)))[1:])
    if p.returncode or got != want:
        bad += 1
        print('BAD', q, p.stderr[-200:] if p.returncode else '', [g for g in got if g not in want][:2], [w for w in want if w not in got][:2], len(got), len(want), flush=True)
    else: ok += 1
print(seed, 'ok', ok, 'bad', bad, 'skipped', skipped)
sys.exit(bad > 0)
