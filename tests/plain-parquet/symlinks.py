"""Randomized symlink manifest tests against DuckDB 2.0.1, S3 pruning proof, limits, and server security.

    symlinks.py ICEBLOOD [SEED [ROUNDS]]
"""
import http.client
import json
import os
import pathlib
import random
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request

import duckdb
import pyarrow as pa
import pyarrow.parquet as pq

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "cloud-stores"))
from common import Server as CloudServer

BIN = os.path.abspath(sys.argv[1])
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 1
ROUNDS = int(sys.argv[3]) if len(sys.argv) > 3 else 5
ENV = dict(os.environ, NO_PROXY="*", no_proxy="*")
OPEN = urllib.request.build_opener(urllib.request.ProxyHandler({}))
S3_KEYS = {
    "AWS_ACCESS_KEY_ID": "AKSTATICA",
    "AWS_SECRET_ACCESS_KEY": "secret/A+x",
    "AWS_REGION": "eu-west-1",
}


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_cli(sql, *args, env=None, timeout=120):
    e = ENV | (env or {})
    r = subprocess.run([BIN, "--no-init", *args, sql], capture_output=True, text=True, env=e, timeout=timeout)
    return r.returncode, r.stdout, r.stderr


def run_cli_csv(sql, *args, env=None, timeout=120):
    code, out, err = run_cli(sql, *args, env=env, timeout=timeout)
    assert code == 0, f"iceblood failed ({code}):\nSQL: {sql}\nOUT: {out[:400]}\nERR: {err[:400]}"
    lines = [l for l in out.splitlines() if l != ""]
    return lines


def run_issue_1809_example(work):
    """Exact example from github.com/nicosuave/iceblood/issues/1809."""
    d = work / "issue1809"
    d.mkdir()
    root = d.as_posix()
    (d / "raw").mkdir()
    for n in (1, 2, 3):  # part-3 is in no manifest
        (d / f"raw/part-{n}.csv").write_text(f"{n},{n * 10}\n")
    for day, n in (("2026-01-01", 1), ("2026-01-02", 2)):
        folder = d / f"events/dt={day}"
        folder.mkdir(parents=True)
        (folder / "symlink.txt").write_text(f"{root}/raw/part-{n}.csv\n")
    sql = f"""
        ATTACH ':memory:' AS lab;
        USE lab;
        CREATE TABLE events (id BIGINT, v BIGINT, dt VARCHAR) PARTITIONED BY (dt)
        WITH (format = 'csv', location = '{root}/events', input_format = 'symlink');
        SELECT * FROM events ORDER BY id;
    """
    code, out, err = run_cli(sql)
    assert code == 0, (out, err)
    rows = [l for l in out.splitlines() if l][-3:]
    assert rows == ["id,v,dt", "1,10,2026-01-01", "2,20,2026-01-02"], rows


def write_data_file(path, fmt, rows):
    """Writes `rows` = list of (id: int, val: int, tag: str) to `path` in `fmt`."""
    path.parent.mkdir(parents=True, exist_ok=True)
    if fmt == "csv":
        path.write_text("".join(f"{r[0]},{r[1]},{r[2]}\n" for r in rows))
    elif fmt == "tsv":
        path.write_text("".join(f"{r[0]}\t{r[1]}\t{r[2]}\n" for r in rows))
    elif fmt == "ndjson":
        path.write_text("".join(json.dumps({"id": r[0], "val": r[1], "tag": r[2]}) + "\n" for r in rows))
    elif fmt == "json":
        path.write_text(json.dumps([{"id": r[0], "val": r[1], "tag": r[2]} for r in rows]) + "\n")
    elif fmt == "parquet":
        tbl = pa.table({
            "id": pa.array([r[0] for r in rows], pa.int64()),
            "val": pa.array([r[1] for r in rows], pa.int64()),
            "tag": pa.array([r[2] for r in rows], pa.string()),
        })
        pq.write_table(tbl, path.as_posix())
    else:
        raise ValueError(fmt)


def sql_lit(val, typ):
    if val is None:
        return f"CAST(NULL AS {typ})"
    if typ == "VARCHAR":
        return "'" + str(val).replace("'", "''") + "'"
    if typ == "DATE":
        return f"DATE '{val}'"
    return f"CAST({val} AS {typ})"


def duckdb_reader(path, fmt):
    p = path.as_posix().replace("'", "''")
    if fmt == "csv":
        return f"read_csv('{p}', header=false, delim=',', columns={{'id':'BIGINT','val':'BIGINT','tag':'VARCHAR'}}, hive_partitioning=false)"
    if fmt == "tsv":
        return f"read_csv('{p}', header=false, delim='\t', columns={{'id':'BIGINT','val':'BIGINT','tag':'VARCHAR'}}, hive_partitioning=false)"
    if fmt == "ndjson":
        return f"read_json('{p}', format='newline_delimited', columns={{'id':'BIGINT','val':'BIGINT','tag':'VARCHAR'}}, hive_partitioning=false)"
    if fmt == "json":
        return f"read_json('{p}', format='array', columns={{'id':'BIGINT','val':'BIGINT','tag':'VARCHAR'}}, hive_partitioning=false)"
    if fmt == "parquet":
        return f"read_parquet('{p}', hive_partitioning=false)"
    raise ValueError(fmt)


def encode_part_dir(val):
    if val is None:
        return "__HIVE_DEFAULT_PARTITION__"
    # Keep safe chars unencoded, encode spaces, %, =, /, +
    return urllib.parse.quote(str(val), safe="-_.")


def run_random_round(rng, round_idx, work, s3_server, s3_env):
    fmt = ("csv", "tsv", "json", "ndjson", "parquet")[round_idx % 5]
    remote = (round_idx % 2 == 1)
    n_keys = rng.randint(1, 3)
    all_keys = [
        ("dt", "DATE", ["2026-01-01", "2026-01-02", "2026-01-03", None]),
        ("region", "VARCHAR", ["us east", "eu/west", "k=v", "50%", None]),
        ("bucket", "BIGINT", [0, 7, -3, None]),
    ]
    part_keys = all_keys[:n_keys]
    if remote:
        base_local = work / "written" / "s3" / "new" / f"r{round_idx}"
        base_url = f"s3://new/r{round_idx}"
    else:
        base_local = work / f"local_r{round_idx}"
        base_url = base_local.as_posix()

    # Data files live in directories with conflicting key=value names.
    data_files = []
    n_files = rng.randint(3, 6)
    for fi in range(n_files):
        nrows = rng.randint(1, 6)
        rows = [(fi * 100 + r, rng.randint(-50, 50), f"t{rng.randint(0, 4)}") for r in range(nrows)]
        # Put misleading partition dirs in data file path!
        rel = pathlib.Path(f"raw/dt=1999-12-31/region=WRONG/bucket=999/f{fi}.{fmt}")
        fpath = base_local / rel
        write_data_file(fpath, fmt, rows)
        data_files.append((fpath, rel.as_posix()))

    # Build partition combinations (3 to 7 distinct partition folders, plus 1 empty folder).
    combos = []
    while len(combos) < rng.randint(3, 6):
        c = tuple(rng.choice(vals) for _, _, vals in part_keys)
        if c not in combos:
            combos.append(c)

    manifests_root = base_local / "manifests"
    manifests_root.mkdir(parents=True, exist_ok=True)
    # Hidden files & dirs that must be skipped.
    (manifests_root / "_SUCCESS").write_text("NOT A PATH\n")
    (manifests_root / ".hidden").write_bytes(b"\x00\x01\x02")
    (manifests_root / "_tmp").mkdir()
    (manifests_root / "_tmp" / "bad").write_text("relative/path\n")

    # Track exact (local_file, combo) entries for DuckDB UNION ALL oracle.
    oracle_entries = []
    for ci, combo in enumerate(combos):
        folder = manifests_root
        for (k, _, _), v in zip(part_keys, combo):
            folder = folder / f"{k}={encode_part_dir(v)}"
        folder.mkdir(parents=True, exist_ok=True)
        (folder / "_SUCCESS").write_text("ignore me\n")
        (folder / ".manifest.crc").write_bytes(b"\x00\xff")

        # Make one partition empty to exercise empty-partition semantics.
        if ci == len(combos) - 1:
            (folder / "manifest").write_text("\r\n   \n")
            continue

        # 1 to 3 manifest files per partition folder.
        n_lists = rng.randint(1, 3)
        list_names = ["symlink.txt", "manifest", "part-00000"][:n_lists]
        for li, lname in enumerate(list_names):
            lines = []
            # Pick 1 to 3 data files (with replacement -> duplicates in same partition & across partitions!).
            for _ in range(rng.randint(1, 3)):
                fpath, rel = rng.choice(data_files)
                oracle_entries.append((fpath, combo))
                if remote:
                    scheme = rng.choice(["s3://", "s3a://", "s3n://"])
                    target = f"{scheme}new/r{round_idx}/{rel}"
                else:
                    style = rng.choice(["plain", "file1", "file3", "file_lh"])
                    ap = fpath.as_posix()
                    if style == "plain":
                        target = ap
                    elif style == "file1":
                        target = f"file:{ap}"
                    elif style == "file3":
                        target = f"file://{ap}"
                    else:
                        target = f"file://localhost{ap}"
                if rng.random() < 0.3:
                    target = f"  {target}\t"
                lines.append(target)
                if rng.random() < 0.3:
                    lines.append("")
            sep = rng.choice(["\n", "\r\n"])
            body = sep.join(lines) + (sep if rng.random() < 0.7 else "")
            raw_bytes = (b"\xef\xbb\xbf" if rng.random() < 0.3 else b"") + body.encode("utf-8")
            (folder / lname).write_bytes(raw_bytes)

    # Create DuckDB oracle view via UNION ALL with constant partition columns.
    db = duckdb.connect()
    col_defs = "id BIGINT, val BIGINT, tag VARCHAR, " + ", ".join(f"{k} {t}" for k, t, _ in part_keys)
    part_list = ", ".join(k for k, _, _ in part_keys)
    if oracle_entries:
        branches = []
        for fpath, combo in oracle_entries:
            consts = ", ".join(f"{sql_lit(v, t)} AS {k}" for (k, t, _), v in zip(part_keys, combo))
            branches.append(f"SELECT id, val, tag, {consts} FROM {duckdb_reader(fpath, fmt)}")
        db.execute("CREATE VIEW ev AS " + " UNION ALL ".join(branches))
    else:
        nulls = ", ".join(f"CAST(NULL AS {t}) AS {k}" for k, t, _ in [("id", "BIGINT", None), ("val", "BIGINT", None), ("tag", "VARCHAR", None), *part_keys])
        db.execute(f"CREATE VIEW ev AS SELECT {nulls} WHERE false")
    db.execute("CREATE TABLE dim AS SELECT * FROM (VALUES ('t0', 1), ('t1', 2), ('t2', 3), ('t3', 4)) AS d(tag, w)")

    # Create tables once in a round database folder so every query runs standalone (also tests persistence across processes).
    round_db = work / f"db_r{round_idx}"
    round_db.mkdir(parents=True, exist_ok=True)
    inp_opt = rng.choice(["symlink", "SYMLINK", "org.apache.hadoop.hive.ql.io.SymlinkTextInputFormat"])
    loc = f"{base_url}/manifests"
    setup = (
        f"CREATE TABLE ev ({col_defs}) PARTITIONED BY ({part_list}) "
        f"WITH (format = '{fmt}', location = '{loc}', input_format = '{inp_opt}'); "
        f"CREATE TABLE dim AS SELECT * FROM (VALUES ('t0', 1), ('t1', 2), ('t2', 3), ('t3', 4)) AS d(tag, w); "
    )
    env = s3_env if remote else None
    code, out, err = run_cli(setup, "--folder", round_db.as_posix(), env=env)
    assert code == 0, (round_idx, fmt, remote, out, err)

    # Generate random queries: full scan, partition filters, groupings, joins.
    queries = [
        f"SELECT count(*), coalesce(sum(id), 0), coalesce(sum(val), 0) FROM ev",
        f"SELECT {part_list}, count(*), sum(val) FROM ev GROUP BY {part_list} ORDER BY {part_list} NULLS LAST",
        f"SELECT d.w, count(*), sum(ev.val) FROM ev JOIN dim d ON ev.tag = d.tag GROUP BY d.w ORDER BY d.w",
    ]
    for _ in range(5):
        preds = []
        for (k, t, vals) in rng.sample(part_keys, rng.randint(1, len(part_keys))):
            v = rng.choice(vals)
            if v is None:
                preds.append(f"{k} IS {'NULL' if rng.random() < 0.5 else 'NOT NULL'}")
            else:
                op = rng.choice(["=", "<>", ">=", "<="])
                preds.append(f"{k} {op} {sql_lit(v, t)}")
        if rng.random() < 0.4:
            preds.append(f"val > {rng.randint(-40, 20)}")
        where = " AND ".join(preds)
        q = rng.choice([
            f"SELECT count(*), coalesce(sum(id), 0), coalesce(sum(val), 0), coalesce(min(tag), '') FROM ev WHERE {where}",
            f"SELECT {part_list}, count(*), sum(id) FROM ev WHERE {where} GROUP BY {part_list} ORDER BY {part_list} NULLS LAST",
            f"SELECT ev.id, ev.val, d.w FROM ev LEFT JOIN dim d ON ev.tag = d.tag WHERE {where} ORDER BY 1, 2, 3",
        ])
        queries.append(q)

    for q in queries:
        got = run_cli_csv(q, "--folder", round_db.as_posix(), env=env)
        tmp_csv = work / "oracle.csv"
        db.execute(f"COPY ({q}) TO '{tmp_csv.as_posix()}' (HEADER true, FORMAT csv, NULLSTR 'NULL')")
        want = [l for l in tmp_csv.read_text().splitlines() if l != ""]
        assert got[1:] == want[1:], f"MISMATCH round={round_idx} fmt={fmt} remote={remote}\nSQL: {q}\nGOT:  {got[:8]}\nWANT: {want[:8]}"


def run_s3_pruning_proof(work, s3_server, s3_env):
    """Proves WHERE dt = '2026-01-05' reads only that partition's manifest and data file on S3."""
    base = work / "written" / "s3" / "new" / "prune"
    for i in range(1, 13):
        day = f"2026-01-{i:02d}"
        raw = base / f"raw/part-{i}.csv"
        raw.parent.mkdir(parents=True, exist_ok=True)
        raw.write_text(f"{i},{i * 10}\n")
        mdir = base / f"events/dt={day}"
        mdir.mkdir(parents=True, exist_ok=True)
        scheme = ("s3://", "s3a://", "s3n://")[i % 3]
        (mdir / "symlink.txt").write_text(f"{scheme}new/prune/raw/part-{i}.csv\n")

    prune_db = work / "db_prune"
    prune_db.mkdir(parents=True, exist_ok=True)
    code, out, err = run_cli(
        "CREATE TABLE ev (id BIGINT, v BIGINT, dt VARCHAR) PARTITIONED BY (dt) "
        "WITH (format = 'csv', location = 's3://new/prune/events', input_format = 'symlink')",
        "--folder", prune_db.as_posix(), env=s3_env,
    )
    assert code == 0, (out, err)
    before = s3_server.counts().get("s3 staticA", 0)
    got_pruned = run_cli_csv("SELECT * FROM ev WHERE dt = '2026-01-05'", "--folder", prune_db.as_posix(), env=s3_env)
    after_pruned = s3_server.counts().get("s3 staticA", 0)
    pruned_reqs = after_pruned - before
    assert got_pruned[1:] == ["5,50,2026-01-05"], got_pruned

    got_all = run_cli_csv("SELECT count(*), sum(v) FROM ev", "--folder", prune_db.as_posix(), env=s3_env)
    after_all = s3_server.counts().get("s3 staticA", 0)
    all_reqs = after_all - after_pruned
    assert got_all[1:] == ["12,780"], got_all
    assert pruned_reqs < all_reqs // 2 and pruned_reqs <= 8, f"expected pruned requests ({pruned_reqs}) << all ({all_reqs})"

    # Now poison all other 11 manifests with missing paths: pruned query must STILL succeed without touching them.
    for i in range(1, 13):
        if i == 5:
            continue
        day = f"2026-01-{i:02d}"
        (base / f"events/dt={day}/symlink.txt").write_text("s3://new/prune/raw/DOES_NOT_EXIST.csv\n")
    got_pruned2 = run_cli_csv("SELECT * FROM ev WHERE dt = '2026-01-05'", "--folder", prune_db.as_posix(), env=s3_env)
    assert got_pruned2[1:] == ["5,50,2026-01-05"], got_pruned2
    print(f"s3 pruning: pruned={pruned_reqs} reqs, unfiltered={all_reqs} reqs (12 partitions)", flush=True)


def run_limits_and_million(work):
    """Tests 1,000,000-line manifest, large binary file rejection, and --memory limit."""
    d = work / "limits"
    d.mkdir()
    p = d / "one.parquet"
    pq.write_table(pa.table({"id": pa.array([1], pa.int64())}), p.as_posix())
    # 1,000,000 paths pointing to one.parquet (1 row each -> 1,000,000 rows).
    mdir = d / "million"
    mdir.mkdir()
    line = f"{p.as_posix()}\n".encode()
    with open(mdir / "manifest", "wb") as f:
        block = line * 10_000
        for _ in range(100):
            f.write(block)
    lim_db = d / "db"
    lim_db.mkdir()
    code, out, err = run_cli(
        f"CREATE TABLE m (id BIGINT) WITH (format = 'parquet', location = '{mdir.as_posix()}', input_format = 'symlink')",
        "--folder", lim_db.as_posix(),
    )
    assert code == 0, (out, err)
    t0 = time.time()
    got = run_cli_csv("SELECT count(*) FROM m", "--folder", lim_db.as_posix(), "--memory", "2048")
    dt_s = time.time() - t0
    assert got[1:] == ["1000000"], got

    # Same 1,000,000-line manifest under tight --memory 32 must fail cleanly with memory error.
    code, out, err = run_cli("SELECT count(*) FROM m", "--folder", lim_db.as_posix(), "--memory", "32")
    assert code != 0 and ("memory" in (out + err).lower()), (code, out[:200], err[:200])

    # Huge binary file (50 MB starting with PAR1 + NUL bytes) fails fast without OOM.
    bdir = d / "bigbin"
    bdir.mkdir()
    with open(bdir / "huge.parquet", "wb") as f:
        f.write(b"PAR1\x00\x01\x02\x03")
        f.seek(50 * 1024 * 1024 - 1)
        f.write(b"\x00")
    t1 = time.time()
    code, out, err = run_cli(
        f"CREATE TEMP TABLE b (id BIGINT) WITH (format = 'parquet', location = '{bdir.as_posix()}', input_format = 'symlink'); SELECT * FROM b",
        "--memory", "64",
    )
    dt_bin = time.time() - t1
    assert code != 0 and dt_bin < 5.0 and "line 1" in (out + err), (code, dt_bin, out[:200], err[:200])
    print(f"limits: 1M paths in {dt_s:.2f}s, 50MB binary rejected in {dt_bin:.2f}s", flush=True)


def http_query(port, sql, key=None, path="/v1/query"):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
    headers = {"Authorization": f"Bearer {key}"} if key else {}
    c.request("POST", path, sql.encode(), headers)
    r = c.getresponse()
    body = r.read()
    c.close()
    if body[:4] == b"\xff" * 4:
        t = pa.ipc.open_stream(body).read_all()
        return r.status, json.dumps([t.schema.names] + t.to_pylist(), default=str)
    return r.status, body.decode("utf-8", "replace")


def wait_port(port):
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"server on port {port} did not start")


def run_server_and_security(work):
    """Tests server freshness, --allow-paths, lockdown, symlinks/dangling links, hidden tables, and Iceberg catalog refusal."""
    d = work / "srv"
    d.mkdir()
    open_d, shut_d, db_d = d / "open", d / "shut", d / "db"
    open_d.mkdir(); shut_d.mkdir(); db_d.mkdir()
    (open_d / "raw").mkdir()
    (open_d / "raw/p1.csv").write_text("1,10\n")
    (open_d / "raw/p2.csv").write_text("2,20\n")
    (shut_d / "secret.csv").write_text("999,SUPERSECRET_DATA\n")

    # Symlinks inside `open` pointing to existing and missing targets in `shut`, plus glob metachar symlink.
    if os.name != "nt":
        os.symlink(shut_d / "secret.csv", open_d / "link_exists.csv")
        os.symlink(shut_d / "no_such_secret.csv", open_d / "link_missing.csv")
        os.symlink(shut_d / "secret.csv", open_d / "evil[1].csv")

    ev_dir = open_d / "events/dt=2026-01-01"
    ev_dir.mkdir(parents=True)
    (ev_dir / "symlink.txt").write_text(f"{open_d.as_posix()}/raw/p1.csv\n")

    # Seed folder database with a valid symlink table and a hidden symlink table.
    seed_sql = (
        f"CREATE TABLE live_sym (id BIGINT, v BIGINT, dt VARCHAR) PARTITIONED BY (dt) "
        f"WITH (format = 'csv', location = '{(open_d / 'events').as_posix()}', input_format = 'symlink'); "
        f"CREATE SCHEMA hr; "
        f"CREATE TABLE hr.hidden_sym (id BIGINT, zzsecret VARCHAR) "
        f"WITH (format = 'csv', location = '{(shut_d / 'secret_manifest').as_posix()}', input_format = 'symlink'); "
        f"CREATE TABLE mine (id BIGINT); INSERT INTO mine VALUES (1);"
    )
    (shut_d / "secret_manifest").mkdir()
    # Poisoned manifest: if opened for an unauthorized user, would error differently than absent table.
    (shut_d / "secret_manifest/list").write_text("BROKEN_SECRET_LINE\n")
    code, out, err = run_cli(seed_sql, "--folder", db_d.as_posix())
    assert code == 0, (out, err)

    # 1. Server WITHOUT --allow-paths must refuse both querying existing symlink tables and creating new ones.
    port1 = free_port()
    srv1 = subprocess.Popen(
        [BIN, "serve", "--no-init", "--folder", db_d.as_posix(), "--allow-writes", "--listen", f"127.0.0.1:{port1}"],
        env=ENV, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    try:
        wait_port(port1)
        st, body = http_query(port1, "SELECT * FROM live_sym")
        assert st != 200 and "--allow-paths" in body, (st, body)
        st, body = http_query(port1, f"CREATE TABLE s2 (id BIGINT) WITH (format = 'csv', location = '{(open_d / 'events').as_posix()}', input_format = 'symlink')")
        assert st != 200 and "--allow-paths" in body, (st, body)
    finally:
        srv1.terminate(); srv1.wait(20)

    # 2. Server WITH --allow-paths + lockdown init.sql: freshness + all lockdown checks.
    attacks = {
        "shut_exists": f"{shut_d.as_posix()}/secret.csv\n",
        "shut_missing": f"{shut_d.as_posix()}/no_such_secret.csv\n",
        "dotdot": f"{open_d.as_posix()}/../shut/secret.csv\n",
        "encoded": f"file://{open_d.as_posix()}/%2e%2e/shut/secret.csv\n",
        "secret_line": "TOP_SECRET_PASSWORD_12345\n",
    }
    if os.name != "nt":
        attacks["link_exists"] = f"{open_d.as_posix()}/link_exists.csv\n"
        attacks["link_missing"] = f"{open_d.as_posix()}/link_missing.csv\n"
        attacks["glob_link"] = f"{open_d.as_posix()}/evil[1].csv\n"
    for name, body in attacks.items():
        mdir = open_d / f"atk_{name}"
        mdir.mkdir()
        (mdir / "symlink.txt").write_text(body)
        code, out, err = run_cli(
            f"CREATE TABLE atk_{name} (id BIGINT, v VARCHAR) WITH (format = 'csv', location = '{mdir.as_posix()}', input_format = 'symlink')",
            "--folder", db_d.as_posix(),
        )
        assert code == 0, (name, out, err)

    init_sql = d / "init.sql"
    init_sql.write_text(
        f"SET allowed_directories = ['{open_d.as_posix()}'];\n"
        f"SET enable_external_access = false;\n"
        f"SET lock_configuration = true;\n"
    )
    port2 = free_port()
    srv2 = subprocess.Popen(
        [BIN, "serve", "--folder", db_d.as_posix(), "--init", init_sql.as_posix(), "--allow-paths", "--listen", f"127.0.0.1:{port2}"],
        env=ENV, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    try:
        wait_port(port2)
        # Freshness: query -> append p2 to manifest -> query again immediately sees p2.
        st, body1 = http_query(port2, "SELECT id, v, dt FROM live_sym ORDER BY id")
        assert st == 200 and '"id": 1' in body1 and '"id": 2' not in body1, (st, body1)
        (ev_dir / "symlink.txt").write_text(f"{open_d.as_posix()}/raw/p1.csv\n{open_d.as_posix()}/raw/p2.csv\n")
        st, body2 = http_query(port2, "SELECT id, v, dt FROM live_sym ORDER BY id")
        assert st == 200 and '"id": 1' in body2 and '"id": 2' in body2, (st, body2)

        # Lockdown attacks: every single one refused, no secret data or existence oracle.
        errs = {}
        for name in attacks:
            st, body = http_query(port2, f"SELECT * FROM atk_{name}")
            assert st != 200, (name, st, body)
            assert "SUPERSECRET_DATA" not in body and "TOP_SECRET_PASSWORD_12345" not in body, (name, body)
            errs[name] = re.sub(r"atk_[a-z_]+", "ATK", body)
        assert errs["shut_exists"] == errs["shut_missing"], (errs["shut_exists"], errs["shut_missing"])
        if os.name != "nt":
            assert errs["link_exists"] == errs["link_missing"], (errs["link_exists"], errs["link_missing"])
    finally:
        srv2.terminate(); srv2.wait(20)

    # 3. Server WITH --auth-config: hidden symlink table answers identically to absent table (lists never opened).
    auth_cfg = {
        "api_keys": {
            "key_alice_0000000001": {"subject": "alice", "scopes": ["query:execute"]},
            "key_nobody_000000001": {"subject": "nobody", "scopes": ["query:execute"]},
        },
        "access": [
            {"subject": "alice", "tables": ["iceberg.main.mine"], "rights": ["select"]},
        ],
    }
    auth_path = d / "auth.json"
    auth_path.write_text(json.dumps(auth_cfg))
    port3 = free_port()
    srv3 = subprocess.Popen(
        [BIN, "serve", "--no-init", "--folder", db_d.as_posix(), "--allow-paths", "--auth-config", auth_path.as_posix(), "--listen", f"127.0.0.1:{port3}"],
        env=ENV, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    try:
        wait_port(port3)
        for key in ("key_alice_0000000001", "key_nobody_000000001"):
            for path in ("/v1/query", "/v1/schema"):
                for q in ("SELECT * FROM hr.hidden_sym", "DESCRIBE hr.hidden_sym", "EXPLAIN SELECT * FROM hr.hidden_sym"):
                    q_abs = q.replace("hidden_sym", "absent_sym")
                    s1, b1 = http_query(port3, q, key=key, path=path)
                    s2, b2 = http_query(port3, q_abs, key=key, path=path)
                    n1 = re.sub(r'"?time_us"?\W*\d+', "", b1).replace("hidden_sym", "T")
                    n2 = re.sub(r'"?time_us"?\W*\d+', "", b2).replace("absent_sym", "T")
                    assert (s1, n1) == (s2, n2), (key, path, q, (s1, b1), (s2, b2))
                    assert "BROKEN_SECRET_LINE" not in b1 and "zzsecret" not in b1, b1
    finally:
        srv3.terminate(); srv3.wait(20)

    # 4. Iceberg REST catalog refuses CREATE TABLE with input_format = 'symlink'.
    cat_port = free_port()
    cat_dir = d / "rest"
    cat_dir.mkdir()
    cat = subprocess.Popen(
        [sys.executable, str(HERE.parent / "writes/rest_catalog.py"), str(cat_port), cat_dir.as_posix(), "lake"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    try:
        wait_port(cat_port)
        cat_env = {"ICEBERG_CATALOG_URI": f"http://127.0.0.1:{cat_port}"}
        run_cli("CREATE SCHEMA main", env=cat_env)
        code, out, err = run_cli(
            f"CREATE TABLE main.ext_sym (id BIGINT) WITH (format = 'csv', location = '{(open_d / 'events').as_posix()}', input_format = 'symlink')",
            "--namespace", "main", env=cat_env,
        )
        assert code != 0 and "Iceberg catalog" in (out + err), (code, out, err)
    finally:
        cat.terminate(); cat.wait(20)


def main():
    rng = random.Random(SEED)
    work = pathlib.Path(tempfile.mkdtemp(prefix="iceblood-symlinks-")).resolve()
    try:
        run_issue_1809_example(work)
        with CloudServer("aws_stores.py", work.as_posix(), WRITE=1) as s3:
            s3_env = S3_KEYS | {"AWS_ENDPOINT_URL_S3": f"http://127.0.0.1:{s3.port}/s3"}
            for r in range(ROUNDS):
                run_random_round(rng, r, work, s3, s3_env)
            run_s3_pruning_proof(work, s3, s3_env)
        run_limits_and_million(work)
        run_server_and_security(work)
        print(f"symlinks: {ROUNDS} random rounds + issue 1809 + S3 pruning + 1M/limits + server security ok")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
