#!/usr/bin/env python3
"""Run the plan_sql execution oracle over TPC-H (22), TPC-DS (99), events, and ClickBench (if present).

Generates small Iceberg tables (default scale 0.01) using DuckDB and pyiceberg, invokes the
`external suite oracle` test in pkg/engine/to_sql_tests.blood, verifies every translated plan
and subtree against direct plan execution (rows and kept types), and prints per-query coverage
plus a refusal-cause table sorted by query count.
"""
import argparse
import collections
import glob
import os
import pathlib
import re
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path[:0] = [str(ROOT / "tests/rewrites"), str(ROOT / "tests/sql-compare"), str(ROOT / "tests/logic")]
import data
import duckdb
import place


SMALL_EVENTS = {
    "events": ("ts", "day", 4, """
        select md5(i::VARCHAR) || md5(i::VARCHAR || 'x')[:16] as event_id, {start} + to_microseconds(h(1) % 86400000000) as ts,
        names[1 + (64 * pow(h(2) % 100000 / 100000, 3))::INTEGER % 64] as event,
        (h(3) % 2400 * 10 + 1)::BIGINT as user_id, md5((i // 7)::VARCHAR) as session_id,
        if(h(4) % 20 = 0, null, 'https://www.example.com/' || ['Home', 'products', 'Cart', 'orders', 'account', 'help'][1 + h(5) % 6] || '/' || h(6) % 500 || '?ref=' || ['mail', 'search', 'ad', 'none'][1 + h(7) % 4]) as url,
        'agent ' || h(8) % 36 as agent, '{{"product_id":"p_' || h(9) % 90 || '","variant":"' || ['A', 'B', 'C'][1 + h(10) % 3] || '","amount":' || h(11) % 10000 || '}}' as properties
        from range({k} * 500, {next} * 500) t(i), (select """ + data.NAMES + """ as names)"""),
    "payments": ("created_at", "day", 6, """
        select i as id, (h(1) % 2400 * 10 + 1)::VARCHAR as user_ref, ['purchase', 'refund', 'transfer', 'fee'][1 + h(2) % 4] as kind,
        ['settled', 'settled', 'settled', 'pending', 'failed'][1 + h(3) % 5] as status,
        ((1 + h(4) % 50000) / 100)::DECIMAL(12, 2) as amount, {start} + to_seconds(h(5) % 86400) as created_at
        from range({k} * 250, {next} * 250) t(i)"""),
    "users": ("created_at", "month", 3, """
        select i * 10 + if(i % 2 = 0, 1, 9) as id, 'user' || id || '@example.com' as email,
        ['US', 'CA', 'MX', 'GB', 'DE'][1 + h(1) % 5] as country, {start} + to_seconds(h(2) % 2400000) as created_at,
        '{{"plan":"' || ['free', 'plus', 'pro'][1 + h(3) % 3] || '","score":' || h(4) % 1000 || ',"notes":"' || repeat(md5(i::VARCHAR), 2) || '"}}' as profile
        from range({k} * 200, {next} * 200) t(i)"""),
    "visits": (None, None, 1, "select i as id, h(1) % 100 as page from range(500) t(i)"),
    "settings": (None, None, 1, "select 'setting_' || i as name, 'value ' || h(1) % 100 as value from range(600) t(i)"),
}


def make_small_suite(suite, folder, scale):
    if os.path.exists(folder):
        shutil.rmtree(folder)
    os.makedirs(folder, exist_ok=True)
    con = data.connect(":memory:")
    by = {}
    if suite == "events":
        for name, (column, unit, files, sql) in SMALL_EVENTS.items():
            by[name] = (column, unit)
            for k in range(files):
                data.copy(con, sql.format(k=k, next=k + 1, start=data.START[unit].format(back=files - 1 - k, k=k)), folder, name, k)
    elif suite == "clickbench":
        import suite as logic
        text = (logic.source() / data.CLICKBENCH / "load.sql").read_text()
        columns = re.findall(r"^    (\w+) ([A-Za-z]+)", text.split(");")[0], re.M)
        values = [f"({data.DRAWN.get(n) or {'TEXT': repr(''), 'VARCHAR': repr('x'), 'CHAR': repr('T'), 'TIMESTAMP': repr('2013-07-15 00:00:00')}.get(t.upper(), 'i % 7')})::{t} as {n}" for n, t in columns]
        hits = 2000
        data.copy(con, f"select {', '.join(values)} from range(0, {hits}) t(i)".replace("{hits}", str(hits)), folder, "hits", 0)
    else:
        place.extensions(con, suite)
        con.execute(f"call {'dbgen' if suite == 'tpch' else 'dsdgen'}(sf = {scale})")
        for (name,) in con.execute("select table_name from duckdb_tables() order by 1").fetchall():
            data.copy(con, f"from {name}", folder, name, 0)
    con.close()
    data.register(folder, by)


def suite_queries(suite):
    if suite == "events":
        return {p.stem: p.read_text().replace("big.d.", "") for p in sorted((ROOT / "tests/events/queries").glob("*.sql"))}
    if suite == "clickbench":
        try:
            return data.queries("clickbench")
        except Exception:
            return None
    return data.queries(suite)


def run_suite(suite, root_dir, scale):
    qs = suite_queries(suite)
    if qs is None:
        print(f"Skipping {suite}: queries not available")
        return None
    sdir = pathlib.Path(root_dir) / suite
    data_dir = sdir / "data"
    qdir = sdir / "queries"
    stamp = sdir / ".stamp"
    if not (stamp.exists() and stamp.read_text().strip() == f"{suite}:{scale}"):
        make_small_suite(suite, str(data_dir), scale)
        stamp.write_text(f"{suite}:{scale}\n")
    if qdir.exists():
        shutil.rmtree(qdir)
    qdir.mkdir(parents=True, exist_ok=True)
    lines = []
    for name, sql in qs.items():
        clean = re.sub(r"^--.*\n", "", sql, flags=re.M).strip().rstrip(";")
        p = qdir / f"{name}.sql"
        p.write_text(clean)
        lines.append(f"{name}\t{p}")
    (sdir / "queries.txt").write_text("\n".join(lines) + "\n")
    env = os.environ.copy()
    env["ICEBLOOD_PLAN_SQL_ORACLE_DIR"] = str(sdir)
    cmd = ["blood", "test", "-k", "external suite oracle", "pkg/engine/to_sql_tests.blood"]
    res = subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True, text=True)
    report_path = sdir / "report.tsv"
    rows = []
    if report_path.exists():
        for line in report_path.read_text().splitlines():
            if line.strip():
                rows.append(line.split("\t"))
    if res.returncode != 0:
        print(f"FAILED {suite} (exit {res.returncode}):\n{res.stdout}\n{res.stderr}")
    return rows, res.returncode


def print_summary(suite, rows):
    whole = [r for r in rows if r[1] == "WHOLE"]
    partial = [r for r in rows if r[1] == "PARTIAL"]
    none = [r for r in rows if r[1] == "NONE"]
    failed = [r for r in rows if r[1] in ("WHOLE_FAIL", "PARTIAL_FAIL", "PREPARE_ERR")]
    print(f"\n=== {suite.upper()} ({len(rows)} queries): {len(whole)} whole, {len(partial)} partial, {len(none)} none, {len(failed)} failed ===")
    for r in failed:
        print(f"  FAIL {r[0]} [{r[1]}]: {' | '.join(r[2:])[:300]}")
    causes = collections.Counter()
    for r in rows:
        if r[1] in ("PARTIAL", "NONE", "PARTIAL_FAIL"):
            causes[r[2]] += 1
    if causes:
        print("\nRefusal causes (sorted by queries affected):")
        print(f"  {'Count':>5}  Cause")
        for cause, n in causes.most_common():
            print(f"  {n:>5}  {cause}")
    if suite in ("tpch", "tpcds"):
        print(f"\nPer-query breakdown ({suite.upper()}):")
        for r in rows:
            status = r[1]
            detail = "" if status == "WHOLE" else f" ({r[2]})"
            print(f"  Q{r[0]:>2}: {status}{detail}")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dir", required=True, help="Scratch directory for small generated tables and reports")
    ap.add_argument("--scale", type=float, default=0.01, help="TPC-H / TPC-DS scale factor (default 0.01)")
    ap.add_argument("--suite", action="append", choices=("tpch", "tpcds", "events", "clickbench"))
    args = ap.parse_args()
    suites = args.suite or ["tpch", "tpcds", "events", "clickbench"]
    rc = 0
    for s in suites:
        out = run_suite(s, args.dir, args.scale)
        if out is None:
            continue
        rows, code = out
        print_summary(s, rows)
        if code != 0:
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
