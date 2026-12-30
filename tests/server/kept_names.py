# Files and Iceberg metadata named by URL on simulated S3 that others overwrite between the statements of three servers,
# one for each setting of validate_external_file_cache: an answer is of one version, of the newest where files are validated,
# and never older than what was seen or written through it before. Metadata with a UUID in its name always gives its own snapshot.
# Usage: kept_names.py BIN S3SIM SEED N
import http.client, os, pyarrow as pa, random, shutil, socket, subprocess, sys, tempfile, time, uuid, duckdb
B, S, seed, N = os.path.abspath(sys.argv[1]), sys.argv[2], int(sys.argv[3]), int(sys.argv[4]); r = random.Random(seed); C = r.choice; ps = []
def port():
    with socket.socket() as s: s.bind(('127.0.0.1', 0)); return s.getsockname()[1]
def wait(p):
    for _ in range(200):
        try: socket.create_connection(('127.0.0.1', p), 1).close(); return
        except OSError: time.sleep(.05)
    raise SystemExit(f'nothing on port {p}')
with tempfile.TemporaryDirectory(prefix='kept-names-') as d:
    os.makedirs(d + '/lake/p'); os.mkdir(d + '/home'); sp = port(); log = open(d + '/log', 'w'); c = duckdb.connect()
    env = {k: v for k, v in os.environ.items() if not k.startswith(('AWS_', 'ICEBERG_'))} | dict(AWS_ENDPOINT_URL=f'http://127.0.0.1:{sp}', AWS_ACCESS_KEY_ID='a', AWS_SECRET_ACCESS_KEY='b', AWS_REGION='us-east-1')
    ps.append(subprocess.Popen([S, '--port', str(sp), d], stdout=log, stderr=log)); wait(sp)
    snaps = []; total = 0
    for i in range(5):
        n = C([1, 40, 3000]); total += n
        q = f'create table default.t as select {i} v, i from range({n}) x(i)' if i == 0 else f'insert into default.t select {i} v, i from range({n}) x(i)'
        p = subprocess.run([B, '--no-init', '--folder', 's3://lake/w', q], env=env, capture_output=True, text=True); assert p.returncode == 0, p.stderr
        m = f'{d}/lake/w/default/t/metadata'; name = f'{i:05}-{uuid.UUID(int=r.getrandbits(128), version=4)}.metadata.json'; shutil.copy(f'{m}/v{i + 1}.metadata.json', f'{m}/{name}'); snaps.append((f's3://lake/w/default/t/metadata/{name}', total, i))
    plain = f's3://lake/w/default/t/metadata/v9.metadata.json'; plain_at = 0; shutil.copy(f'{m}/{snaps[0][0].split("/")[-1]}', f'{m}/v9.metadata.json')
    F = 4; ver = [0] * F; seen = [0] * F; rowsof = {}
    def outside(k):
        ver[k] += 1; n = C([1, 7, 2000, 30000]); rowsof[k, ver[k]] = n; o = f'{d}/lake/p/{k}.parquet'
        c.execute(f"copy (select {ver[k]}::bigint v, i, 'x' || i t from range({n}) x(i)) to '{d}/tmp.parquet' (row_group_size 2048)"); os.replace(d + '/tmp.parquet', o)
    for k in range(F): outside(k)
    class Refused(Exception): pass
    servers = []
    for mode in ('', 'VALIDATE_ALL', 'NO_VALIDATION'):
        hp = port(); open(f'{d}/init{len(servers)}.sql', 'w').write(f"set validate_external_file_cache = '{mode}';" if mode else '-- nothing')
        ps.append(subprocess.Popen([B, 'serve', '--init', f'{d}/init{len(servers)}.sql', '--folder', d + '/home', '--listen', f'127.0.0.1:{hp}', '--allow-writes', '--allow-paths'], env=env, stdout=log, stderr=log)); wait(hp); servers.append((mode, hp, [0] * F))
    def ask(hp, q):
        h = http.client.HTTPConnection('127.0.0.1', hp, timeout=30); h.request('POST', '/v1/query', q.encode(), {'Accept': 'text/csv'}); a = h.getresponse(); b = a.read(); h.close()
        if a.status != 200: raise Refused(b.decode())
        return [tuple(x.values()) for x in pa.ipc.open_stream(b).read_all().to_pylist()] if b[:1] != b'{' else []
    bad = stale = gone = 0; away = False
    for n in range(N):
        K = r.random()
        if K < .22: outside(r.randrange(F)); continue
        if K < .27:
            i = r.randrange(5); shutil.copy(f'{m}/{snaps[i][0].split("/")[-1]}', f'{m}/v9.metadata.json'); plain_at = i; seen_plain = None; continue
        mode, hp, seen = C(servers); x = lambda q: ask(hp, q); k = r.randrange(F); u = f's3://lake/p/{k}.parquet'
        def say(*a): global bad; bad += 1; print('BAD', seed, n, mode or 'default', *a, flush=True)
        try:
            if K < .33:
                ver[k] += 1; m1 = C([1, 9, 5000]); rowsof[k, ver[k]] = m1; ask(hp, f"copy (select {ver[k]}::bigint v, i, 'x' || i t from range({m1}) x(i)) to '{u}' (format parquet)"); seen[k] = ver[k]; continue
            if K < .55:
                s, want, last = C(snaps); g = x(C([f'select count(*) n, max(v) v from "{s}"', f'select count(i), max(v) from "{s}" where i >= 0', f'select sum(n)::bigint, max(v) from (select v, count(*) n from "{s}" group by v)']))[0]
                if tuple(map(int, g)) != (want, last): say('snapshot', g, (want, last))
                continue
            if K < .62:
                g = x(f'select count(*) n, max(v) v from "{plain}"')[0]; g = tuple(map(int, g)); ok = [(a, b) for _, a, b in snaps]
                if g not in ok or mode != 'NO_VALIDATION' and g != ok[plain_at]: say('plain metadata', g, ok[plain_at])
                elif g != ok[plain_at]: stale += 1
                continue
            Q = r.randrange(4); f = f"read_parquet('{u}')" if C([0, 1]) else f"'{u}'"
            if Q == 0: v, w, z = x(f'select min(v) a, max(v) b, count(*) from {f}')[0]
            elif Q == 1: v, w, z = x(f"select min(v) a, max(v) b, count(t) from {f} where i >= 0 and t <> ''")[0]
            elif Q == 2: v, w, z = x(f'select min(a.v) a, max(b.v) b, count(*) c from {f} a join {f} b using (i)')[0]
            else:
                g = x(f'select v, i, t from {f}'); v, w, z = min(a[0] for a in g), max(a[0] for a in g), len(g)
                if any(t != f'x{i}' for _, i, t in g): say('texts', u)
            if v != w or rowsof[k, v] != z: say('mixed versions', u, (v, w, z), ver[k])
            elif mode != 'NO_VALIDATION' and v != ver[k]: say('old version', u, v, ver[k])
            elif v < seen[k]: say('older than seen before', u, v, seen[k], ver[k])
            else: stale += v != ver[k]; seen[k] = v
        except Refused as e: say('error', str(e)[:300], K)
    print(f'{seed}: {N} steps, {bad} bad, {stale} older answers without validation')
    for p in ps[::-1]: p.terminate(); p.wait()
sys.exit(bool(bad))
