# heavy_buckets.py BIN SEED N [ROWS]: random single-key text/binary `GROUP BY .. ORDER BY count(*) DESC LIMIT n`
# compared against DuckDB AND against `--without heavy-keys`.
# Covers skew, NULL as most frequent key, empty strings, long shared prefixes, ties at limit, uniform (must fall back),
# few groups (`limit + offset` > distinct), Round 2 triggers (`count(nv)` + collisions), constant keys beside text key,
# BLOB keys, HAVING, OFFSET, secondary ORDER BY, extra aggregates, WHERE, UNION ALL, Iceberg position/equality deletes,
# COLLATE nocase (case-normalized comparison), and error-raising expressions on omitted rows.
import csv, datetime, io, os, random, subprocess, sys, tempfile
import duckdb

BIN = os.path.abspath(sys.argv[1])
SEED = int(sys.argv[2])
N = int(sys.argv[3])
ROWS = int(sys.argv[4]) if len(sys.argv) > 4 else 2_200_000

db = duckdb.connect()
bad = 0
used = 0
two_rounds = 0
given_up = 0


def norm_val(v, is_float=False, is_nocase=False, is_blob=False):
    if v is None:
        return "NULL"
    if isinstance(v, bool):
        return str(v).lower()
    if is_blob:
        if isinstance(v, (bytes, bytearray, memoryview)):
            return bytes(v).hex()
        s = str(v)
        if s.startswith("\\x"):
            return s[2:].lower()
        return s.encode("utf-8").hex()
    if is_float or isinstance(v, float):
        f = float(v)
        if f != f:
            return "nan"
        if f == 0.0:
            return "0"
        return f"{f:.7g}"
    if isinstance(v, datetime.datetime) and v.microsecond:
        return str(v).rstrip("0")
    s = str(v)
    if is_nocase:
        s = s.lower()
    return s


def norm_row(row, float_cols, nocase_cols, blob_cols):
    return tuple(norm_val(v, i in float_cols, i in nocase_cols, i in blob_cols) for i, v in enumerate(row))


def norm_csv_row(row, float_cols, nocase_cols, blob_cols):
    out = []
    for i, v in enumerate(row):
        if v == "NULL":
            out.append("NULL")
        elif i in float_cols:
            if v == "":
                out.append("NULL")
            elif v.lower() == "nan":
                out.append("nan")
            else:
                f = float(v)
                out.append("0" if f == 0.0 else f"{f:.7g}")
        elif i in blob_cols:
            if v == "":
                out.append("")
            elif v.startswith("\\x"):
                out.append(v[2:].lower())
            else:
                out.append(v.encode("utf-8").hex())
        elif i in nocase_cols:
            out.append(v.lower())
        else:
            out.append(v)
    return tuple(out)


MODES = ["skew", "skew_null", "skew_round2", "skew_ties", "skew_prefix", "skew_empty", "uniform", "few_groups", "unique"]


def make_table(R, d, idx, rows, forced_mode=None):
    C = R.choice
    mode = forced_mode if forced_mode is not None else C(["skew", "skew", "skew_null", "skew_ties", "skew_prefix", "skew_empty", "skew_round2", "uniform", "unique", "few_groups"])
    files = C([1, 2, 4])
    long_pfx = "https://cdn.example.org/assets/2026/04/shared-long-prefix-for-buckets/"

    if mode == "skew":
        u_expr = f"case when hash(i, 1) % 100 < 15 then 'https://example.com/hot/page/' || (hash(i, 2) % 20) || '/index.html' else 'https://example.com/rare/item/' || (hash(i, 3) % {rows // 2 + 1}) || '/view.html' end"
        nv_expr = "case when hash(i, 4) % 5 = 0 then null else (hash(i, 5) % 50)::int end"
    elif mode == "skew_null":
        # NULL is the most frequent key (~8% of rows).
        u_expr = f"case when hash(i, 1) % 12 = 0 then null when hash(i, 1) % 100 < 20 then 'https://example.com/top/url/' || (hash(i, 2) % 15) || '/index.html' else 'https://example.com/tail/url/' || (hash(i, 3) % {rows // 2 + 1}) || '/page.html' end"
        nv_expr = "case when hash(i, 4) % 6 = 0 then null else (hash(i, 5) % 50)::int end"
    elif mode == "skew_ties":
        # 24 groups with identical exact counts at the top boundary (~12% of rows).
        top_n = max(min(rows // 8, rows - 100), 240)
        u_expr = f"case when i < {top_n} then 'https://example.com/tied-group/' || (i % 24) || '/equal-count.html' else 'https://example.com/noise/url/' || (hash(i, 3) % {rows // 2 + 1}) || '/item.html' end"
        nv_expr = "(hash(i, 5) % 50)::int"
    elif mode == "skew_prefix":
        # Every key shares a 70-byte prefix; differs only at the tail.
        u_expr = f"case when hash(i, 1) % 100 < 15 then '{long_pfx}' || 'hot_' || (hash(i, 2) % 20) else '{long_pfx}' || 'tail_' || (hash(i, 3) % {rows // 2 + 1}) end"
        nv_expr = "case when hash(i, 4) % 4 = 0 then null else (hash(i, 5) % 50)::int end"
    elif mode == "skew_empty":
        # Empty strings mixed with NULLs and long URLs.
        u_expr = f"case when hash(i, 1) % 20 = 0 then '' when hash(i, 1) % 20 = 1 then null when hash(i, 1) % 100 < 22 then 'https://example.com/popular/path/' || (hash(i, 2) % 15) || '/home' else 'https://example.com/single/path/' || (hash(i, 3) % {rows // 2 + 1}) || '/page' end"
        nv_expr = "case when hash(i, 4) % 4 = 0 then null else (hash(i, 5) % 50)::int end"
    elif mode == "skew_round2":
        # Heaviest raw-count URLs have mostly NULL `nv`, while second-tier URLs have non-null `nv` -> triggers Round 2 on `count(nv)` and on tiny 16-bucket collisions.
        u_expr = f"case when hash(i, 1) % 100 < 10 then 'https://example.com/null-heavy/' || (hash(i, 2) % 15) || '/page.html' when hash(i, 1) % 100 < 18 then 'https://example.com/dense-nv/' || (hash(i, 2) % 20) || '/page.html' else 'https://example.com/other/item/' || (hash(i, 3) % {rows // 2 + 1}) || '/page.html' end"
        nv_expr = "case when hash(i, 1) % 100 < 10 then (case when hash(i, 4) % 12 = 0 then 1::int else null end) else (hash(i, 5) % 50)::int end"
    elif mode == "uniform":
        u_expr = f"'https://example.com/uniform/key/' || (hash(i, 1) % {rows // 3 + 1}) || '/page.html'"
        nv_expr = "(hash(i, 5) % 50)::int"
    elif mode == "unique":
        u_expr = "'https://example.com/unique/row/' || i::varchar || '/detail.html'"
        nv_expr = "(hash(i, 5) % 50)::int"
    else:  # few_groups: fewer distinct groups than limit + offset
        u_expr = "'https://example.com/small-set/group-' || (hash(i, 1) % 6) || '/page.html'"
        nv_expr = "case when hash(i, 4) % 3 = 0 then null else (hash(i, 5) % 50)::int end"

    paths = []
    for f in range(files):
        lo = rows * f // files
        hi = rows * (f + 1) // files
        p = os.path.join(d, f"b_{idx}_{f}.parquet")
        paths.append(p)
        db.execute(f"""
            COPY (
                SELECT
                    u,
                    case when u is null then null else u::blob end AS ub,
                    case when u is null then null
                         when i % 2 = 0 then upper(u)
                         else lower(u) end AS unc,
                    (hash(i, 11) % 100)::int AS v,
                    nv,
                    (hash(i, 12) % 60)::int AS m
                FROM (
                    SELECT i, {u_expr} AS u, {nv_expr} AS nv
                    FROM range({lo}, {hi}) r(i)
                )
            ) TO '{p}' (ROW_GROUP_SIZE {C([4096, 16384, 65536])})
        """)
    return paths, mode


def run_iceblood(cmd, sql, timeout=120):
    return subprocess.run([*cmd, sql], capture_output=True, text=True, timeout=timeout)


def check_iceberg_deletes_and_errors(d):
    global bad
    lake_dir = os.path.join(d, "lake_del")
    os.makedirs(lake_dir, exist_ok=True)
    # Use small-enough table when ROWS is small (tiny.sh), or ~ROWS rows when release.
    n_rows = min(max(ROWS, 2000), 2_050_000)
    init_sql = f"""
        CREATE TABLE hits_del AS
        SELECT
            CASE WHEN range % 25 = 0 THEN NULL
                 WHEN range % 15 = 0 THEN 'https://example.com/del-hot/' || (range % 10) || '/index.html'
                 ELSE 'https://example.com/del-rare/' || (range // 2) || '/page.html' END AS u,
            (range % 100)::int AS v,
            CASE WHEN range = {n_rows - 1} THEN 'bad_int' ELSE (range % 10)::text END AS bads
        FROM range({n_rows});
        DELETE FROM hits_del WHERE v < 20;
    """
    p = subprocess.run([BIN, "--folder", lake_dir, "--workers", "2", init_sql], capture_output=True, text=True, timeout=180)
    if p.returncode != 0:
        bad += 1
        print(f"BAD deletes setup rc={p.returncode}\n  {p.stderr[-400:]}", flush=True)
        return

    q = "SELECT u, count(*) AS c, sum(v) AS sv FROM hits_del GROUP BY u ORDER BY c DESC, u NULLS LAST LIMIT 10"
    p_on = subprocess.run([BIN, "--no-init", "--folder", lake_dir, "--mode", "csv", "--workers", "2", "--memory", "64", q], capture_output=True, text=True, timeout=120)
    p_off = subprocess.run([BIN, "--no-init", "--folder", lake_dir, "--mode", "csv", "--workers", "2", "--memory", "64", "--without", "heavy-keys", q], capture_output=True, text=True, timeout=120)
    if p_on.returncode != 0 or p_off.returncode != 0 or p_on.stdout != p_off.stdout:
        bad += 1
        print(f"BAD deletes mismatch rc=({p_on.returncode},{p_off.returncode})\n  on: {p_on.stdout[:300]}\n  off: {p_off.stdout[:300]}\n  err: {p_on.stderr[-300:]}", flush=True)

    # Error-raising cast in omitted row must still fail.
    for q_err in [
        "SELECT u, count(*) AS c, count(bads::int) FROM hits_del GROUP BY u ORDER BY c DESC LIMIT 5",
        "SELECT u, count(*) AS c, sum(x) FROM (SELECT u, bads::int AS x FROM hits_del) t GROUP BY u ORDER BY c DESC LIMIT 5",
    ]:
        pe = subprocess.run([BIN, "--no-init", "--folder", lake_dir, "--workers", "2", "--memory", "64", q_err], capture_output=True, text=True, timeout=120)
        if pe.returncode == 0:
            bad += 1
            print(f"BAD error swallowed: {q_err}", flush=True)


with tempfile.TemporaryDirectory(prefix="iceblood-buckets-") as d:
    check_iceberg_deletes_and_errors(d)

    paths, mode = [], ""
    per_table = 3 if N >= 18 else 2
    table_num = 0
    for k in range(N):
        R = random.Random(SEED * 1013 + k)
        C = R.choice
        if k % per_table == 0:
            for old in paths:
                os.unlink(old)
            cur_rows = R.randint(max(int(ROWS * 0.92), 1000), ROWS)
            forced = MODES[table_num] if table_num < len(MODES) else None
            paths, mode = make_table(R, d, k, cur_rows, forced)
            table_num += 1

        src = "read_parquet([" + ", ".join(f"'{p}'" for p in paths) + "])"
        use_union = R.random() < 0.18
        from_sql = f"(SELECT * FROM {src} UNION ALL SELECT * FROM {src})" if use_union else src

        key_kind = C(["text", "text", "text", "const_text", "blob", "nocase"])
        if key_kind == "text":
            keys = ["u"]
            blob_cols, nocase_cols = set(), set()
        elif key_kind == "const_text":
            keys = ["1", "u"]
            blob_cols, nocase_cols = set(), set()
        elif key_kind == "blob":
            keys = ["ub"]
            blob_cols, nocase_cols = {0}, set()
        else:
            keys = ["unc COLLATE nocase"]
            blob_cols, nocase_cols = set(), {0}

        count_agg = "count(nv)" if mode == "skew_round2" else C(["count(*)", "count(*)", "count(*)", "count(nv)"])
        extra_aggs = R.sample(["sum(v)", "avg(v)", "min(v)", "max(m)"], C([0, 0, 1, 2]))
        aggs = [count_agg] + extra_aggs

        select_items = [f"{expr} AS k{i}" for i, expr in enumerate(keys)]
        select_items += [f"{expr} AS a{i}" for i, expr in enumerate(aggs)]
        group_by = ", ".join(str(i + 1) for i in range(len(keys)))

        where = C(["", "", "", "", " WHERE v >= 10", " WHERE m < 50"])
        having = C(["", "", "", "", " HAVING count(*) > 2", " HAVING sum(v) > 50"])
        lim = C([1, 3, 5, 10, 10, 20])
        off = C([0, 0, 0, 2, 5])
        if mode == "few_groups":
            lim, off = C([10, 20]), C([0, 5, 10])

        order_terms = ["a0 DESC"]
        # Secondary tie-breaker on the key (for nocase, avoid tying output on raw case differences).
        if key_kind != "nocase" and R.random() < 0.7:
            k_pos = len(keys) - 1
            order_terms.append(f"k{k_pos} {C(['ASC', 'DESC'])} {C(['NULLS FIRST', 'NULLS LAST'])}")

        base_q = f"SELECT {', '.join(select_items)} FROM {from_sql}{where} GROUP BY {group_by}{having}"
        full_q = f"{base_q} ORDER BY {', '.join(order_terms)} LIMIT {lim} OFFSET {off}"

        float_cols = {len(keys) + i for i, expr in enumerate(aggs) if expr.startswith("avg")}
        whole = [norm_row(r, float_cols, nocase_cols, blob_cols) for r in db.execute(f"{base_q} ORDER BY {', '.join(order_terms)}").fetchall()]
        groups_set = set(whole)
        want = whole[off : off + lim]

        workers = R.randint(1, 8)
        cache_args = [] if C([True, False]) else ["--cache-memory", "0"]
        mem_args = C([["--memory", "64"], ["--memory", "128"], ["--memory", "200"], []])
        base_cmd = [BIN, "--no-init", "--mode", "csv", "--workers", str(workers), *cache_args, *mem_args]

        p = run_iceblood([*base_cmd, "--stats"], full_q)
        if p.returncode != 0:
            bad += 1
            print(f"BAD rc={p.returncode} seed={SEED} k={k} mode={mode}\n  {full_q}\n  {p.stderr[-400:]}", flush=True)
            continue

        if "heavy buckets:" in p.stderr:
            used += 1
            if "(2 rounds," in p.stderr:
                two_rounds += 1
        else:
            given_up += 1

        got = [norm_csv_row(r, float_cols, nocase_cols, blob_cols) for r in list(csv.reader(io.StringIO(p.stdout)))[1:] if r]

        order_cols = [len(keys)]  # a0
        for term in order_terms[1:]:
            col_name = term.split()[0]
            order_cols.append(int(col_name[1:]))

        ok = (
            len(got) == len(want)
            and len(set(got)) == len(got)
            and all(r in groups_set for r in got)
            and [[r[c] for c in order_cols] for r in got] == [[r[c] for c in order_cols] for r in want]
        )

        # Also compare directly against `--without heavy-keys` on the exact same query (normalizing case for nocase).
        p_off = run_iceblood([*base_cmd, "--without", "heavy-keys"], full_q)
        if p_off.returncode != 0:
            ok = False
        else:
            got_off = [norm_csv_row(r, float_cols, nocase_cols, blob_cols) for r in list(csv.reader(io.StringIO(p_off.stdout)))[1:] if r]
            if len(got) != len(got_off) or [[r[c] for c in order_cols] for r in got] != [[r[c] for c in order_cols] for r in got_off]:
                ok = False

        if not ok:
            bad += 1
            if bad <= 5:
                print(
                    f"BAD seed={SEED} k={k} mode={mode} key={key_kind} w={workers}\n  {full_q}\n  got ({len(got)}): {got[:4]}\n  want ({len(want)}): {want[:4]}\n  not_in_groups: {[r for r in got if r not in groups_set][:3]}\n  stderr: {p.stderr[-300:]}",
                    flush=True,
                )

print(f"seed={SEED}: {N} queries, {bad} bad, used={used}, two_rounds={two_rounds}, given_up={given_up}")
sys.exit(1 if bad else 0)
