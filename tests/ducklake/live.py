"""Reads DuckLake catalogs that DuckDB is writing at the same time.

    python3 tests/ducklake/live.py ICEBLOOD [--postgres 'host=... port=... user=... dbname=...'] [--seconds N]

Every transaction of the writer adds a row and deletes the oldest one, so that each snapshot has 10 rows in succession. One
that has other rows was put together from two states. Runs with SQLite's rollback journal, with its write-ahead log, and with
PostgreSQL if a server is given, each with rows in the catalog and rows in files.
"""
import argparse, os, shutil, sqlite3, subprocess, sys, tempfile, time

WRITER = """
import duckdb, sys, time
target, extra, limit, seconds = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4])
db = duckdb.connect()
db.sql(f"ATTACH '{target}' AS lake (DATA_INLINING_ROW_LIMIT {limit}{extra})")
i, end = 10, time.time() + seconds
while time.time() < end:
    try:
        db.sql("BEGIN"); db.sql(f"INSERT INTO lake.t VALUES ({i}, 'row {i}')"); db.sql(f"DELETE FROM lake.t WHERE id = {i - 10}"); db.sql("COMMIT")
        i += 1
        if i % 40 == 0: db.sql("CALL ducklake_flush_inlined_data('lake')")
        if i % 60 == 0: db.sql("CALL ducklake_merge_adjacent_files('lake')")
    except duckdb.Error as e:
        try: db.sql("ROLLBACK")
        except duckdb.Error: pass
print(i)
"""


MYSQL_WRITER = r"""
import duckdb, os, sys, time
conn_str, data_dir, limit, seconds = sys.argv[1], sys.argv[2], int(sys.argv[3]), float(sys.argv[4])
db = duckdb.connect()
db.sql("LOAD mysql")
db.sql(f"ATTACH '{conn_str}' AS raw (TYPE mysql)")
def my(q):
    esc = q.replace("'", "''")
    db.sql(f"CALL mysql_execute('raw', '{esc}')")
i, snap, end = 10, 3, time.time() + seconds
if limit == 0:
    # Seed 10 single-row files so each snapshot atomically adds one file and retires the oldest.
    db.sql("BEGIN")
    my("UPDATE `dllive`.`ducklake_data_file` SET end_snapshot = 3 WHERE end_snapshot IS NULL")
    for k in range(10):
        fn = f"live-{k}.parquet"
        p = f"{data_dir}/main/t/{fn}"
        db.sql(f"COPY (SELECT {k}::INTEGER AS id, 'row {k}'::VARCHAR AS s) TO '{p}' (FORMAT parquet, FIELD_IDS {{'id': 1, 's': 2}})")
        sz = os.path.getsize(p)
        my(f"INSERT INTO `dllive`.`ducklake_data_file` (data_file_id, table_id, begin_snapshot, end_snapshot, path, path_is_relative, file_format, record_count, file_size_bytes, footer_size, row_id_start) VALUES ({10 + k}, 1, 3, NULL, '{fn}', true, 'parquet', 1, {sz}, 100, {10 + k})")
    my("INSERT INTO `dllive`.`ducklake_snapshot` (snapshot_id, snapshot_time, schema_version, next_catalog_id, next_file_id) VALUES (3, UTC_TIMESTAMP(6), 1, 2, 20)")
    db.sql("COMMIT")
    snap = 4
while time.time() < end:
    try:
        if limit > 0:
            db.sql("BEGIN")
            my(f"INSERT INTO `dllive`.`ducklake_inlined_data_1_1` (_ducklake_row_id, _ducklake_begin_snapshot, _ducklake_end_snapshot, id, s) VALUES ({i}, {snap}, NULL, {i}, 'row {i}')")
            my(f"UPDATE `dllive`.`ducklake_inlined_data_1_1` SET _ducklake_end_snapshot = {snap} WHERE id = {i - 10} AND _ducklake_end_snapshot IS NULL")
            my(f"INSERT INTO `dllive`.`ducklake_snapshot` (snapshot_id, snapshot_time, schema_version, next_catalog_id, next_file_id) VALUES ({snap}, UTC_TIMESTAMP(6), 1, 2, 1)")
            db.sql("COMMIT")
        else:
            fn = f"live-{i}.parquet"
            p = f"{data_dir}/main/t/{fn}"
            db.sql(f"COPY (SELECT {i}::INTEGER AS id, 'row {i}'::VARCHAR AS s) TO '{p}' (FORMAT parquet, FIELD_IDS {{'id': 1, 's': 2}})")
            sz = os.path.getsize(p)
            db.sql("BEGIN")
            my(f"INSERT INTO `dllive`.`ducklake_data_file` (data_file_id, table_id, begin_snapshot, end_snapshot, path, path_is_relative, file_format, record_count, file_size_bytes, footer_size, row_id_start) VALUES ({10 + i}, 1, {snap}, NULL, '{fn}', true, 'parquet', 1, {sz}, 100, {10 + i})")
            my(f"UPDATE `dllive`.`ducklake_data_file` SET end_snapshot = {snap} WHERE data_file_id = {i}")
            my(f"INSERT INTO `dllive`.`ducklake_snapshot` (snapshot_id, snapshot_time, schema_version, next_catalog_id, next_file_id) VALUES ({snap}, UTC_TIMESTAMP(6), 1, 2, {11 + i})")
            db.sql("COMMIT")
        i += 1
        snap += 1
    except duckdb.Error:
        try: db.sql("ROLLBACK")
        except duckdb.Error: pass
print(i)
"""


def run(iceblood, name, target, extra, limit, seconds, log=None, mysql_conn=None):
    import duckdb
    d = tempfile.mkdtemp(prefix="ducklake")
    target = target.replace("DIR", d)
    db = duckdb.connect()
    db.sql(f"ATTACH '{target}' AS lake (DATA_PATH '{d}/data', DATA_INLINING_ROW_LIMIT {limit}{extra})")
    db.sql("CREATE TABLE lake.t (id INTEGER, s VARCHAR)")
    db.sql("INSERT INTO lake.t SELECT i, 'row ' || i FROM range(10) r(i)")
    db.close()
    held = None
    if log:
        held = sqlite3.connect(f"{d}/c.sqlite")
        held.execute("PRAGMA journal_mode = WAL")
        held.execute("PRAGMA wal_autocheckpoint = 50")
        held.execute("SELECT count(*) FROM ducklake_snapshot").fetchall()
    if mysql_conn:
        w = subprocess.Popen([sys.executable, "-c", MYSQL_WRITER, mysql_conn, f"{d}/data", str(limit), str(seconds)], stdout=subprocess.PIPE, text=True)
    else:
        w = subprocess.Popen([sys.executable, "-c", WRITER, target, extra, str(limit), str(seconds)], stdout=subprocess.PIPE, text=True)
    q = "SELECT count(*), max(id) - min(id), count(DISTINCT s), max(id) FROM lake.t"
    statements = "; ".join([f"ATTACH '{target}' AS lake (TYPE ducklake{extra})"] + [q] * 20)
    asked, bad, seen, logs = 0, [], set(), 0
    while w.poll() is None:
        logs += os.path.exists(f"{d}/c.sqlite-wal") and os.path.getsize(f"{d}/c.sqlite-wal") > 0
        p = subprocess.run([iceblood, "--no-init", statements], capture_output=True, text=True, timeout=60)
        rows = [x for x in p.stdout.splitlines() if x[:1].isdigit()]
        asked += len(rows)
        seen.update(x.split(",")[3] for x in rows)
        bad += [x for x in rows if not x.startswith("10,9,10,")]
        # Files of a snapshot can be gone once it has been merged and cleaned up, but nothing cleans up here.
        if p.returncode: bad.append(p.stderr.strip()[:300])
    print(f"{name}, inlining up to {limit}: {asked} answers of {len(seen)} snapshots, the writer got to {w.stdout.read().strip()}, {len(bad)} wrong" + (f", a log was there {logs} times" if log else ""))
    for x in bad[:3]: print("  ", x)
    shutil.rmtree(d)
    return len(bad) > 0 or len(seen) < 3


def main():
    a = argparse.ArgumentParser()
    a.add_argument("iceblood")
    a.add_argument("--postgres")
    a.add_argument("--mysql")
    a.add_argument("--seconds", type=float, default=8)
    args = a.parse_args()
    bad = False
    for limit in [10, 0]:
        bad |= run(args.iceblood, "journal", "ducklake:sqlite:DIR/c.sqlite", "", limit, args.seconds)
        bad |= run(args.iceblood, "log", "ducklake:sqlite:DIR/c.sqlite", "", limit, args.seconds, log=True)
        bad |= run(args.iceblood, "duckdb", "ducklake:duckdb:DIR/c.ducklake", "", limit, args.seconds)
        if args.postgres:
            import duckdb
            db = duckdb.connect()
            db.sql(f"ATTACH '{args.postgres}' AS raw (TYPE postgres)")
            db.sql("DROP SCHEMA IF EXISTS raw.dllive CASCADE")
            db.sql("CREATE SCHEMA raw.dllive")
            db.close()
            bad |= run(args.iceblood, "PostgreSQL", f"ducklake:postgres:{args.postgres}", ", META_SCHEMA 'dllive'", limit, args.seconds)
        if args.mysql:
            import duckdb
            db = duckdb.connect()
            db.sql("LOAD mysql")
            db.sql(f"ATTACH '{args.mysql}' AS raw (TYPE mysql)")
            db.sql("DROP SCHEMA IF EXISTS raw.dllive")
            db.close()
            bad |= run(args.iceblood, "MySQL", f"ducklake:mysql:{args.mysql}", ", METADATA_SCHEMA 'dllive'", limit, args.seconds, mysql_conn=args.mysql)
    raise SystemExit(bad)


if __name__ == "__main__":
    main()
