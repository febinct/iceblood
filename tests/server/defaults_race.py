"""defaults_race.py ICEBLOOD SEED SECONDS: INSERTs that leave columns out, while other clients add, drop and rename these, set and drop their defaults,
replace the table, compact it and delete from it.

An INSERT may take the defaults of any moment while it ran, and they go with the column, whatever it is called by now. So each value has to be a default
that the column with this field id had in one of the table's versions between the start of the INSERT and its commit. Tables of format 2 and 3, by
the seed."""
import http.client, json, os, pathlib, random, shutil, socket, subprocess, sys, tempfile, threading, time

from pyiceberg.table import StaticTable

BINARY, SEED, SECONDS = os.path.abspath(sys.argv[1]), int(sys.argv[2]), float(sys.argv[3])
FORMAT = 2 + SEED % 2
# The kernel's times of files are up to 10 ms behind.
BEHIND = .011
root = tempfile.mkdtemp(prefix='iceblood-defaults-')
os.mkdir(root + '/lake')
with socket.socket() as s:
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
over, lock, last = threading.Event(), threading.Lock(), 100
inserts, changes = [], []


def number():
    global last
    with lock:
        last += 1
        return last


def ask(sql):
    """Whether it worked, and when it began."""
    start = time.time()
    c = http.client.HTTPConnection('127.0.0.1', port, timeout=60)
    try:
        c.request('POST', '/v1/query', sql)
        r = c.getresponse()
        r.read()
        return r.status == 200, start
    except OSError: return False, start
    finally: c.close()


def insert(k):
    rnd = random.Random(f'{SEED} insert {k}')
    while not over.is_set():
        if rnd.random() < .12:
            # The table stays small, as each version is read.
            ask(f'delete from b where tag < {last - 25}')
            continue
        n = number()
        sql = rnd.choice([f'insert into b (id, tag) select id, {n} from a where id % 97 = 3', f'insert into b (id, tag) values (1, {n})'])
        inserts.append((n, sql, *ask(sql)))


def change(k):
    rnd = random.Random(f'{SEED} change {k}')
    while not over.is_set():
        c, n = rnd.choice('xy'), number()
        changes.append(ask(rnd.choice([
            f'alter table b add column {c} integer default {n}', f'alter table b add column {c} integer default {n}', f'alter table b add column {c} integer',
            f'alter table b alter column {c} set default {n}', f'alter table b alter column {c} set default {n}',
            f'alter table b alter column {c} drop default', f'alter table b alter column {c} drop default', f'alter table b drop column {c}',
            f"alter table b rename column {c} to {'y' if c == 'x' else 'x'}",
            f"create or replace table b with ('format-version' = '{FORMAT}') as select id, tag from b where id % 3 <> 0",
            "call system.rewrite_data_files('b', options => map('rewrite-all', 'true'))"]))[0])
        time.sleep(rnd.random() * .01)


class Version:
    """A metadata file: its number, when it was there at the latest, and the name and default of each column by field id."""
    def __init__(self, file):
        said = json.loads(file.read_text())
        self.file, self.number, self.time, self.snapshot = str(file), int(file.name[1:].split('.')[0]), file.stat().st_ctime, said.get('current-snapshot-id')
        # Format 2 has no defaults of its own.
        kept = {int(k.rsplit('.', 1)[1]): int(v) for k, v in said.get('properties', {}).items() if k.startswith('iceblood.default-sql.')}
        fields = next(s for s in said['schemas'] if s['schema-id'] == said['current-schema-id'])['fields']
        self.columns = {f['id']: (f['name'], kept.get(f['id'], f.get('write-default'))) for f in fields if f['name'] in 'xy'}


server = subprocess.Popen([BINARY, 'serve', '--listen', f'127.0.0.1:{port}', '--no-init', '--folder', root + '/lake', '--temp', root, '--allow-writes'],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    for _ in range(200):
        try: socket.create_connection(('127.0.0.1', port)).close(); break
        except OSError: time.sleep(.05)
    for sql in (f"create table b (id integer, tag integer) with ('format-version' = '{FORMAT}')", 'create table a as select r::integer id from range(300) x(r)'):
        if not ask(sql)[0]: sys.exit(f'FAIL {sql}')
    crew = [threading.Thread(target=f, args=(k,)) for f, n in ((insert, 4), (change, 3)) for k in range(n)]
    for t in crew: t.start()
    time.sleep(SECONDS)
    over.set()
    for t in crew: t.join()
finally:
    server.terminate()
    server.wait()

versions = sorted((Version(f) for f in pathlib.Path(root, 'lake/b/metadata').glob('v*.metadata.json')), key=lambda v: v.number)
began = {n: (sql, start) for n, sql, ok, start in inserts if ok}
known, read = set(), set()
checked = renamed = bad = 0
for i, v in enumerate(versions):
    if v.snapshot is None or v.snapshot in read: continue
    read.add(v.snapshot)
    rows = StaticTable.from_metadata(v.file).scan().to_arrow().to_pylist()
    tags = {r['tag'] for r in rows}
    for n in tags - known:
        if n not in began: continue
        sql, start = began[n]
        seen = [w for k, w in enumerate(versions[:i + 1]) if versions[min(k + 1, len(versions) - 1)].time + BEHIND >= start or k == i]
        for field, (name, _) in v.columns.items():
            may = {w.columns[field][1] if field in w.columns else None for w in seen}
            got = {r[name] for r in rows if r['tag'] == n}
            checked += 1
            renamed += any(field in w.columns and w.columns[field][0] != name for w in seen)
            if len(got) == 1 and got <= may: continue
            bad += 1
            print(f'FAIL {sql}: {name} is {got}, its defaults were {may}, in version {v.number} of {[(w.number, w.columns) for w in seen]}')
    known |= tags
shutil.rmtree(root)
print(f'seed {SEED}, format {FORMAT}: {len(began)} inserts, {sum(changes)} of {len(changes)} changes, {len(versions)} versions, {checked} values checked, {renamed} of renamed columns, {bad} wrong')
sys.exit(bad > 0 or checked == 0)
