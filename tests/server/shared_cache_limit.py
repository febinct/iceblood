"""With a shared `/dev/shm` block cache, an engine's private memory limit counts only its own small page cache, not the full `--cache-memory` pool in `/dev/shm`.

Fails on 0.3.0 (which adds `--cache-memory` to the engine's private limit and never spills under `--total-memory 400 --cache-memory 1000`) and passes once shared `/dev/shm` cache is no longer double-counted. Only on Linux with `/dev/shm`. Starts its own server."""
import glob, http.client, os, shutil, socket, subprocess, sys, tempfile, threading, time

if sys.platform != 'linux':
    print('skipped: only on Linux')
    sys.exit(0)

B = sys.argv[1] if len(sys.argv) > 1 else os.environ['ICEBLOOD']
MB = 1_000_000
SQL = (
    "SELECT count(*) AS n, sum(c) AS s FROM ("
    "SELECT u, count(*) AS c FROM ("
    "SELECT 'https://example.com/path/item/' || (i * 7919 % 6000000) AS u FROM range(12000000) t(i)"
    ") GROUP BY u ORDER BY c DESC LIMIT 10)"
)


def shm_free():
    try:
        st = os.statvfs('/dev/shm')
        return st.f_bavail * st.f_frsize
    except OSError:
        return 0


if shm_free() < 1400 * MB:
    print('skipped: /dev/shm too small for shared cache test')
    sys.exit(0)

with socket.create_server(('127.0.0.1', 0)) as s:
    PORT = s.getsockname()[1]

tmp = tempfile.mkdtemp(prefix='iceblood-shared-limit-')
p = subprocess.Popen(
    [
        B, 'serve', '--no-init', '--folder', tmp, '--temp', tmp,
        '--workers', '2', '--total-memory', '400', '--cache-memory', '1000',
        '--queries', '2', '--listen', f'127.0.0.1:{PORT}',
    ],
    stderr=subprocess.DEVNULL,
)

peak_anon, max_temp, stop = 0, 0, False


def watch():
    global peak_anon, max_temp
    while not stop:
        for stat in glob.glob('/proc/[0-9]*/stat'):
            try:
                if int(open(stat).read().rsplit(')', 1)[1].split()[1]) != p.pid:
                    continue
                for line in open(stat[:-4] + 'status'):
                    if line.startswith('RssAnon:'):
                        peak_anon = max(peak_anon, int(line.split()[1]) * 1024)
            except (OSError, IndexError, ValueError):
                pass
        size = 0
        for root, _, files in os.walk(tmp):
            for fn in files:
                try:
                    size += os.path.getsize(os.path.join(root, fn))
                except OSError:
                    pass
        max_temp = max(max_temp, size)
        time.sleep(0.02)


try:
    for _ in range(100):
        try:
            socket.create_connection(('127.0.0.1', PORT), 1).close()
            break
        except OSError:
            time.sleep(0.05)
    t = threading.Thread(target=watch, daemon=True)
    t.start()
    t0 = time.monotonic()
    c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=120)
    c.request('POST', '/v1/query', SQL)
    r = c.getresponse()
    body = r.read()
    c.close()
    dt = time.monotonic() - t0
    stop = True
    t.join()
    assert r.status == 200, (r.status, body[:300])
    assert (10).to_bytes(8, 'little') in body and (20).to_bytes(8, 'little') in body, 'wrong result'
    print(f'peak_anon={peak_anon / MB:.0f} MB, max_temp={max_temp / MB:.0f} MB, {dt:.2f} s')
    assert max_temp >= 50 * MB, f'expected spilling under --total-memory 400 with /dev/shm --cache-memory 1000, got max_temp={max_temp / MB:.0f} MB'
    assert peak_anon < 800 * MB, f'private memory {peak_anon / MB:.0f} MB exceeded budget (shared /dev/shm cache double-counted)'
finally:
    stop = True
    p.terminate()
    p.wait()
    shutil.rmtree(tmp, ignore_errors=True)
