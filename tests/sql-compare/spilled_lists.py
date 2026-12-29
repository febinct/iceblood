# Differential test of UNNEST spilling inside a batch: random list sources (range, Parquet list columns, string_split,
# lists of lists/structs, multiple lists), outer texts in keys/outputs/aggregates, WITH ORDINALITY, outer joins with
# empty/NULL lists, NULL elements, joins before/after UNNEST, and every sink under tight --memory limits, against DuckDB.
# Usage: spilled_lists.py BIN SEED COUNT [ROWS]
import sys, os, re, random, subprocess, tempfile, csv, io, duckdb

B = sys.argv[1]
seed = int(sys.argv[2])
N = int(sys.argv[3])
ROWS = int(sys.argv[4]) if len(sys.argv) > 4 else 12

R = random.Random(seed)
C = R.choice

def parse_bytes(s):
    m = re.match(r"([\d,.]+)\s*(bytes|KB|MB|GB)", s.strip())
    if not m: return 0
    v = float(m.group(1).replace(",", ""))
    u = {"bytes": 1, "KB": 1e3, "MB": 1e6, "GB": 1e9}[m.group(2)]
    return v * u

def parse_spill(explain_out):
    written = peak = 0
    for line in explain_out.splitlines():
        m = re.search(r"([\d,.]+\s*(?:bytes|KB|MB|GB)) at most in tables and groups", line)
        if m: peak = parse_bytes(m.group(1))
        m = re.search(r"([\d,.]+\s*(?:bytes|KB|MB|GB)) written to temporary files", line)
        if m: written = parse_bytes(m.group(1))
    return written, peak

def norm(v):
    if v is None or v == "NULL": return "NULL"
    if isinstance(v, bool): return str(v).lower()
    if isinstance(v, float): return "%.9g" % v
    try:
        if isinstance(v, str) and v != "" and re.match(r"^-?\d+\.\d+$", v):
            return "%.9g" % float(v)
    except (ValueError, TypeError):
        pass
    return str(v)

def run_ib(args, q):
    return subprocess.run([B, *args, q], capture_output=True, text=True)

def read_csv_rows(text):
    rows = list(csv.reader(io.StringIO(text)))
    return [[norm(v) for v in (r or [""])] for r in rows[1:]]

with tempfile.TemporaryDirectory(prefix="iceblood-spilled-lists-") as d:
    c = duckdb.connect()
    # Scale list lengths so 1 single scan batch (<= 4096 rows) still crosses SPREAD_CHECK (65536) on normal builds
    # and crosses SPREAD_CHECK (128) on tiny builds when ROWS is small.
    base_len = max(250, min(14000, 140000 // max(ROWS, 1)))
    short_len = max(120, base_len // 2)
    split_len = max(200, min(9000, 100000 // max(ROWS, 1)))

    # Single-row-group Parquet tables so every scan of `t` is ONE batch.
    c.execute(f"""
        COPY (
            SELECT
                i AS id,
                i % 3 AS g,
                CASE WHEN i % 5 = 0 THEN NULL ELSE 'outer_' || CAST(i AS VARCHAR) || '_' || repeat('x', (i % 9) + 1) END AS s,
                CASE
                    WHEN i % 7 = 0 THEN NULL
                    WHEN i % 7 = 1 THEN []::BIGINT[]
                    ELSE list_transform(range({base_len} + (i % 5)), lambda x: CASE WHEN x % 19 = 0 THEN NULL ELSE x END)
                END AS xs,
                CASE
                    WHEN i % 6 = 0 THEN NULL
                    WHEN i % 6 = 1 THEN []::VARCHAR[]
                    ELSE list_transform(range({short_len} + (i % 4)), lambda x: CASE WHEN x % 17 = 0 THEN NULL ELSE 'v_' || CAST(i AS VARCHAR) || '_' || CAST(x AS VARCHAR) END)
                END AS ss,
                CASE
                    WHEN i % 8 = 0 THEN []::STRUCT(a BIGINT, t VARCHAR)[]
                    ELSE list_transform(range({short_len} + (i % 3)), lambda x: {{'a': x, 't': CASE WHEN x % 11 = 0 THEN NULL ELSE 'st_' || CAST(x % 23 AS VARCHAR) END}})
                END AS st,
                CASE
                    WHEN i % 6 = 0 THEN NULL
                    ELSE string_agg(CAST(e AS VARCHAR), ',')
                END AS csv
            FROM range({ROWS}) r(i)
            CROSS JOIN LATERAL (SELECT e FROM range({split_len} + (i % 3)) g(e))
            GROUP BY i
            ORDER BY i
        ) TO '{d}/t.parquet' (FORMAT PARQUET, ROW_GROUP_SIZE 100000)
    """)
    c.execute(f"""
        COPY (
            SELECT i AS id, i % 4 AS k, 'side_' || CAST(i AS VARCHAR) AS side_s
            FROM range({max(4, ROWS)}) r(i)
            WHERE i % 3 != 2
        ) TO '{d}/side.parquet' (FORMAT PARQUET, ROW_GROUP_SIZE 100000)
    """)
    c.execute(f"""
        COPY (
            SELECT
                i AS id,
                'nest_' || CAST(i AS VARCHAR) AS s,
                list_transform(range(60), lambda x: range({max(80, base_len // 40)} + (x % 3))) AS ll
            FROM range({max(3, min(ROWS, 8))}) r(i)
        ) TO '{d}/nested.parquet' (FORMAT PARQUET, ROW_GROUP_SIZE 100000)
    """)
    T = f"'{d}/t.parquet'"
    SIDE = f"'{d}/side.parquet'"
    NESTED = f"'{d}/nested.parquet'"

    def ujoin(join_kw, expr):
        return f"LEFT JOIN {expr} ON true" if join_kw == "LEFT JOIN" else f"CROSS JOIN {expr}"

    def gen(idx):
        outer_expr = C([
            "t.s",
            "coalesce(t.s, 'nil') || ':' || cast(t.id as varchar)",
            "case when t.id % 4 = 0 then null else 'pfx_' || cast(t.id as varchar) || '_' || coalesce(t.s, 'z') end",
        ])
        kind = idx % 10 if idx < 10 else R.randrange(10)
        # 0: GROUP BY over range(...) with outer computed text in keys & aggregates
        if kind == 0:
            n_el = max(base_len, 10000) if ROWS >= 8 else base_len
            src = C([
                f"range({n_el})",
                f"range({n_el} + t.id % 3)",
            ])
            rollup = C(["", "", "rollup"])
            grp = "rollup (1, 2)" if rollup else "1, 2"
            return ("group", f"""
                SELECT count(*), sum(c), min(ok), max(ok), min(ik), max(ik), min(mx), max(mx), sum(coalesce(length(ok), 0) * (c + 1))
                FROM (
                    SELECT {outer_expr} AS ok,
                           cast(t.id as varchar) || ':' || cast(u.j as varchar) AS ik,
                           count(*) AS c,
                           max({outer_expr}) AS mx
                    FROM {T} t, unnest({src}) AS u(j)
                    GROUP BY {grp}
                )
            """)
        # 1: GROUP BY over Parquet list column (xs or ss) with NULLs, empty lists, outer texts
        if kind == 1:
            col = C(["t.xs", "t.ss"])
            join_kw = C(["CROSS JOIN", "LEFT JOIN"])
            ord_sql = C(["", " WITH ORDINALITY"])
            u_cols = "u(v, pos)" if ord_sql else "u(v)"
            extra = "coalesce(cast(u.pos as varchar), 'N')" if ord_sql else "coalesce(cast(u.v as varchar), 'N')"
            return ("group", f"""
                SELECT count(*), sum(c), min(ok), max(ok), min(ik), max(ik), min(mn), max(mx), sum(coalesce(length(ok), 0))
                FROM (
                    SELECT {outer_expr} AS ok,
                           cast(t.id as varchar) || '_' || {extra} AS ik,
                           count(*) AS c,
                           min({outer_expr}) AS mn,
                           max(cast(u.v as varchar)) AS mx
                    FROM {T} t {ujoin(join_kw, f'unnest({col}){ord_sql} AS {u_cols}')}
                    GROUP BY 1, 2
                )
            """)
        # 2: GROUP BY over string_split with outer texts + COUNT(DISTINCT ...)
        if kind == 2:
            join_kw = C(["CROSS JOIN", "LEFT JOIN"])
            return ("group", f"""
                SELECT count(*), sum(c), sum(cd), min(ok), max(ok), min(ik), max(ik)
                FROM (
                    SELECT {outer_expr} AS ok,
                           cast(t.id as varchar) || '/' || coalesce(u.v, 'NULL') AS ik,
                           count(*) AS c,
                           count(distinct {outer_expr}) AS cd
                    FROM {T} t {ujoin(join_kw, "unnest(string_split(t.csv, ',')) AS u(v)")}
                    GROUP BY 1, 2
                )
            """)
        # 3: Single huge list without a table: unnest(range(N))
        if kind == 3:
            total = max(140000, base_len * ROWS) if ROWS >= 8 else max(4000, base_len * ROWS)
            return ("group", f"""
                SELECT count(*), sum(c), min(k), max(k)
                FROM (
                    SELECT 'const_' || cast(u.j as varchar) AS k, count(*) AS c
                    FROM unnest(range({total})) AS u(j)
                    GROUP BY 1
                )
            """)
        # 4: List of structs unnested with outer texts
        if kind == 4:
            join_kw = C(["CROSS JOIN", "LEFT JOIN"])
            return ("group", f"""
                SELECT count(*), sum(c), min(ok), max(ok), min(k), max(k), min(st_t), max(st_t)
                FROM (
                    SELECT {outer_expr} AS ok,
                           cast(t.id as varchar) || '#' || coalesce(cast(u.x.a as varchar), 'N') AS k,
                           count(*) AS c,
                           max(u.x.t) AS st_t
                    FROM {T} t {ujoin(join_kw, 'unnest(t.st) AS u(x)')}
                    GROUP BY 1, 2
                )
            """)
        # 5: Multiple lists unnested side by side with outer texts
        if kind == 5:
            return ("group", f"""
                SELECT count(*), sum(c), min(ok), max(ok), min(k), max(k), min(mx_b), max(mx_b)
                FROM (
                    SELECT ok,
                           cast(id as varchar) || ':' || coalesce(cast(a as varchar), 'N') || ':' || coalesce(b, 'N') AS k,
                           count(*) AS c,
                           max(b) AS mx_b
                    FROM (
                        SELECT t.id AS id, {outer_expr} AS ok, unnest(t.xs) AS a, unnest(t.ss) AS b
                        FROM {T} t
                    )
                    GROUP BY 1, 2
                )
            """)
        # 6: UNNEST after/before JOIN (inner, left, semi, anti, self-join)
        if kind == 6:
            mode = C(["inner", "left", "self", "semi", "anti"])
            if mode == "inner":
                frm = f"{T} t JOIN {SIDE} side ON t.id = side.id, unnest(range({base_len} + t.id % 2)) AS u(j)"
                ot = "coalesce(t.s, 'n') || '+' || side.side_s"
            elif mode == "left":
                frm = f"{T} t LEFT JOIN {SIDE} side ON t.id = side.id, unnest(range({base_len} + t.id % 2)) AS u(j)"
                ot = "coalesce(t.s, 'n') || '+' || coalesce(side.side_s, 'm')"
            elif mode == "self":
                frm = f"{T} t JOIN {T} AS t2 ON t.id = t2.id, unnest(range({base_len} + t.id % 2)) AS u(j)"
                ot = "coalesce(t.s, 'n') || '|' || coalesce(t2.s, 'n')"
            elif mode == "semi":
                frm = f"{T} t, unnest(range({base_len} + t.id % 2)) AS u(j) WHERE EXISTS (SELECT 1 FROM {SIDE} side WHERE side.id = t.id)"
                ot = outer_expr
            else:
                frm = f"{T} t, unnest(range({base_len} + t.id % 2)) AS u(j) WHERE NOT EXISTS (SELECT 1 FROM {SIDE} side WHERE side.id = t.id)"
                ot = outer_expr
            return ("group", f"""
                SELECT count(*), sum(c), min(ok), max(ok), min(ik), max(ik)
                FROM (
                    SELECT {ot} AS ok,
                           cast(t.id as varchar) || ':' || cast(u.j as varchar) AS ik,
                           count(*) AS c
                    FROM {frm}
                    GROUP BY 1, 2
                )
            """)
        # 7: Nested UNNEST (list of lists)
        if kind == 7:
            return ("group", f"""
                SELECT count(*), sum(c), min(ok), max(ok), min(ik), max(ik)
                FROM (
                    SELECT nested.s || '_' || cast(nested.id as varchar) AS ok,
                           cast(nested.id as varchar) || ':' || cast(u1.pos as varchar) || ':' || cast(u2.v as varchar) AS ik,
                           count(*) AS c
                    FROM {NESTED} nested, unnest(nested.ll) WITH ORDINALITY AS u1(sub, pos), unnest(u1.sub) AS u2(v)
                    GROUP BY 1, 2
                )
            """)
        # 8: Collect + ORDER BY / LIMIT (Top-N / Cutoff) and Quantile (.Retry(.Quantile))
        if kind == 8:
            if C([True, False]):
                return ("top", f"""
                    SELECT t.id, {outer_expr} AS ok, u.j, ({outer_expr} || '_' || cast(u.j as varchar)) AS full_t
                    FROM {T} t, unnest(range({base_len} + t.id % 2)) AS u(j)
                    ORDER BY u.j DESC, t.id ASC
                    LIMIT 40
                """)
            return ("group", f"""
                SELECT t.id, {outer_expr} AS ok, count(*), median(u.j), quantile_cont(u.j, 0.75)
                FROM {T} t, unnest(range({base_len} + t.id % 3)) AS u(j)
                GROUP BY 1, 2
                ORDER BY 1
            """)
        # 9: Ordered Outlet (COPY TO parquet) preserving exact row order across mid-batch flushes
        out_pq = f"{d}/copy_{idx}.parquet"
        return ("copy", (out_pq, outer_expr, f"""
            COPY (
                SELECT t.id, {outer_expr} AS ok, u.j, coalesce(t.s, 'nil') || ':' || cast(u.j as varchar) AS full_t
                FROM {T} t, unnest(range({base_len})) AS u(j)
            ) TO '{out_pq}' (FORMAT PARQUET)
        """))

    ok = bad = spilled = mid_batch = 0
    for i in range(N):
        mem = C([1, 2, 4])
        workers = C([1, 2, 4])
        kind, payload = gen(i)
        flags = ["--memory", str(mem), "--workers", str(workers)]
        if kind == "copy":
            out_pq, ok_expr, q = payload
            r = run_ib(flags, q)
            if r.returncode != 0:
                bad += 1
                print("BAD copy", q, r.stderr[-500:], flush=True)
                continue
            # Verify exact row count, values, and strict order (t.id asc, u.j asc within each id)
            got = c.execute(f"""
                WITH w AS (
                    SELECT row_number() OVER () AS rn, id, ok, j, full_t FROM '{out_pq}'
                ),
                chk AS (
                    SELECT rn, id, ok, j, full_t,
                           lag(id) OVER (ORDER BY rn) AS pid,
                           lag(j) OVER (ORDER BY rn) AS pj
                    FROM w
                )
                SELECT count(*),
                       sum(CASE WHEN pid IS NOT NULL AND (id < pid OR (id = pid AND j != pj + 1)) THEN 1 ELSE 0 END),
                       min(ok), max(ok), min(full_t), max(full_t)
                FROM chk
            """).fetchone()
            want = c.execute(f"""
                SELECT count(*), 0, min(ok), max(ok), min(full_t), max(full_t)
                FROM (
                    SELECT t.id, {ok_expr} AS ok, u.j,
                           coalesce(t.s, 'nil') || ':' || cast(u.j as varchar) AS full_t
                    FROM {T} t, unnest(range({base_len})) AS u(j)
                )
            """).fetchone()
            os.remove(out_pq)
            if [norm(x) for x in got] != [norm(x) for x in want]:
                bad += 1
                print("BAD copy order/data", q, "got=", got, "want=", want, flush=True)
            else:
                ok += 1
            continue

        q = payload
        want = [[norm(v) for v in x] for x in c.execute(q).fetchall()]
        if kind != "top":
            want.sort()
        r = run_ib(flags, q)
        got = read_csv_rows(r.stdout)
        if kind != "top":
            got.sort()
        if r.returncode != 0 or got != want:
            bad += 1
            print(f"BAD #{i} mem={mem} w={workers}", q.strip(), r.stderr[-500:], "got=", got[:3], "want=", want[:3], flush=True)
            continue
        ok += 1
        # Check spill telemetry on single-batch UNNEST queries.
        ex = run_ib(flags, "EXPLAIN ANALYZE " + q)
        w_bytes, p_bytes = parse_spill(ex.stdout)
        if w_bytes > 0:
            spilled += 1
            if p_bytes > 0 and w_bytes > p_bytes:
                mid_batch += 1

    # Row error inside a long UNNEST (failed cast mid-list) must fail cleanly.
    err_q = f"SELECT count(*) FROM {T} t, unnest(range({base_len})) u(j) WHERE cast(CASE WHEN u.j = {base_len - 1} THEN 'bad' ELSE '1' END AS INT) = 1"
    r = run_ib(["--memory", "1", "--workers", "2"], err_q)
    if r.returncode == 0:
        bad += 1
        print("BAD expected cast error in long UNNEST", flush=True)
    else:
        ok += 1

print(f"{seed} ok {ok} bad {bad} spilled {spilled} mid_batch {mid_batch}")
sys.exit(bool(bad))
