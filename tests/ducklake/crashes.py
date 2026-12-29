"""Kills iceblood in the middle of writes to a DuckLake catalog in an SQLite file, and lets several write at once.

    python3 tests/ducklake/crashes.py ICEBLOOD [--postgres 'host=... port=... user=... dbname=...']

strace, if it is there, ends an INSERT at each of its writes, syncs, truncations, links and removals in turn. Whoever opens the catalog next, SQLite, DuckDB or
iceblood, must find it whole, as it was before the INSERT or after it. Then processes insert, update and delete at the same time, beside
SQLite's own connections: every change that was reported as done must be there, once. The same on a PostgreSQL server, if one is given,
in the schema `dlcrowd`.
"""

import argparse, collections, concurrent.futures, os, re, shutil, sqlite3, subprocess, tempfile

ARGS = argparse.ArgumentParser()
ARGS.add_argument("iceblood")
ARGS.add_argument("--postgres")
ARGS = ARGS.parse_args()
BIN = ARGS.iceblood
CALLS = ["pwrite64", "write", "fsync", "fdatasync", "ftruncate", "unlink", "unlinkat", "link", "linkat", "rename", "renameat", "renameat2", "mkdir"]


def attach(folder):
    if folder.endswith("/server"):
        return f"ATTACH 'ducklake:postgres:{ARGS.postgres}' AS l (DATA_PATH '{folder}/d/', META_SCHEMA 'dlcrowd');"
    return f"ATTACH 'ducklake:sqlite:{folder}/c.sqlite' AS l (DATA_PATH '{folder}/d/');"


def run(folder, sql, before=()):
    r = subprocess.run([*before, BIN, "--no-init", attach(folder) + sql], capture_output=True, text=True)
    return r.returncode, r.stdout, r.stderr


def must(folder, sql):
    code, out, err = run(folder, sql)
    assert code == 0, f"{sql}: {err}"
    return out.split()[1:]


def by_sqlite(folder):
    c = sqlite3.connect(f"{folder}/c.sqlite")
    assert c.execute("PRAGMA integrity_check").fetchall() == [("ok",)]
    n = c.execute("SELECT sum(record_count) FROM ducklake_data_file WHERE end_snapshot IS NULL").fetchone()[0] or 0
    c.close()
    return n


def by_duckdb(folder):
    import duckdb

    c = duckdb.connect()
    c.execute("INSTALL ducklake; INSTALL sqlite; LOAD ducklake; LOAD sqlite")
    c.execute(attach(folder))
    n = c.execute("SELECT count(*) FROM l.t").fetchone()[0]
    c.close()
    return n


def by_iceblood(folder):
    return int(must(folder, "SELECT count(*) AS n FROM l.t")[0])


def with_log(folder):
    """Leaves commits in a write-ahead log, as a connection that was cut off does."""
    c = sqlite3.connect(f"{folder}/c.sqlite")
    c.execute("PRAGMA journal_mode=WAL")
    c.execute("PRAGMA wal_autocheckpoint=0")
    for k in range(3):
        c.execute("INSERT INTO ducklake_metadata VALUES (?, 'x', NULL, NULL)", (f"k{k}",))
        c.commit()
    for end in ["", "-wal"]:
        shutil.copy(f"{folder}/c.sqlite{end}", f"{folder}/kept{end}")
    c.close()
    for end in ["", "-wal"]:
        shutil.move(f"{folder}/kept{end}", f"{folder}/c.sqlite{end}")


def crash(top, name, start, sql, then):
    """Ends `sql` at every call that changes files, and returns how often the catalog was found in each state."""
    base = f"{top}/{name}"
    os.mkdir(base)
    start(base)
    # The data files have the path of the folder in their catalog, so every try takes its place.
    shutil.copytree(base, f"{base}-start")

    def reset():
        shutil.rmtree(base)
        shutil.copytree(f"{base}-start", base)

    trace = f"{top}/{name}.trace"
    code, _, err = run(base, sql, ["strace", "-f", "-o", trace, "-e", "trace=" + ",".join(CALLS)])
    assert code == 0, err
    made = collections.Counter(re.findall(r"^\d+ +(\w+)\(", open(trace).read(), re.M))
    seen = collections.Counter()
    for call in CALLS:
        for k in range(1, made[call] + 1):
            for look in then:
                reset()
                run(base, sql, ["strace", "-f", "-o", "/dev/null", "-e", f"trace={call}", "-e", f"inject={call}:signal=KILL:when={k}"])
                try:
                    n = look(base)
                    assert n == by_iceblood(base) == by_sqlite(base), "readers don't agree"
                    # And it can be written to again.
                    must(base, "INSERT INTO l.t VALUES (100)")
                    assert by_sqlite(base) == n + 1
                except Exception as e:
                    raise AssertionError(f"{name}: killed at {call} {k}, then {look.__name__}: {e}") from e
                seen[n] += 1
    return seen


def created(folder):
    must(folder, "CREATE TABLE l.t (i INT); INSERT INTO l.t VALUES (1), (2)")


def logged(folder):
    created(folder)
    with_log(folder)


def crashes(top):
    looks = [by_sqlite, by_iceblood]
    probe = f"{top}/try"
    try:
        os.mkdir(probe)
        created(probe)
        assert by_duckdb(probe) == 2
        looks.append(by_duckdb)
    except ImportError:
        print("without DuckDB")
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        tasks = {n: pool.submit(crash, top, n, s, "INSERT INTO l.t VALUES (3), (4), (5)", looks) for n, s in [("plain", created), ("logged", logged)]}
        for name, t in tasks.items():
            seen = t.result()
            assert set(seen) == {2, 5}, seen
            print(f"{name}: killed {sum(seen.values())} times, {seen[2]} before the commit and {seen[5]} after it")


def crowd(top):
    base = f"{top}/crowd"
    os.mkdir(base)
    must(base, FILL)

    def beside(k):
        c = sqlite3.connect(f"{base}/c.sqlite", timeout=60, isolation_level=None)
        c.execute("BEGIN IMMEDIATE")
        c.execute("INSERT INTO ducklake_metadata VALUES (?, 'x', NULL, NULL)", (f"k{k}",))
        c.execute("COMMIT")
        c.close()

    all_at_once(base, beside)
    by_sqlite(base)
    c = sqlite3.connect(f"{base}/c.sqlite")
    assert c.execute("SELECT count(*) FROM ducklake_metadata WHERE key LIKE 'k%'").fetchone() == (12,)
    c.close()


FILL = "CREATE OR REPLACE TABLE l.t (i INT, n INT); INSERT INTO l.t SELECT 1000 + i, 0 FROM range(8) r(i)"


def all_at_once(base, beside):
    def one(k):
        match k % 5:
            case 4:
                beside(k)
            case 3:
                must(base, f"UPDATE l.t SET n = n + 1 WHERE i = {1000 + k % 2}")
            case _:
                must(base, f"INSERT INTO l.t VALUES ({k}, 0)")

    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        list(pool.map(one, range(60)))
    assert must(base, "SELECT i FROM l.t WHERE i < 1000 ORDER BY i") == [str(k) for k in range(60) if k % 5 < 3]
    assert must(base, "SELECT count(*) AS n FROM l.t WHERE i >= 1000") == ["8"]
    assert must(base, "SELECT sum(n) AS n FROM l.t") == ["12"]


with tempfile.TemporaryDirectory() as top:
    crowd(top)
    print("SQLite: all changes of 60 writers are there")
    if ARGS.postgres:
        os.mkdir(f"{top}/server")
        must(f"{top}/server", FILL)
        all_at_once(f"{top}/server", lambda k: must(f"{top}/server", f"DELETE FROM l.t WHERE i = {k}"))
        print("PostgreSQL: all changes of 60 writers are there")
    if shutil.which("strace"):
        crashes(top)
    else:
        print("without strace, no writer is killed")
