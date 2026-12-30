# macro_lambdas.py BIN SEED N: random named macros and lambda-returning macros, nested calls,
# nulls/empty lists, lists of structs/lists, collations, GROUP BY, windows, prepared statements,
# DO blocks, and temp views — compared against hand-expanded lambdas (fresh names) in iceblood
# and DuckDB 2.0.1.
import csv, io, random, subprocess, sys
import concurrent.futures as F
import duckdb

B = sys.argv[1]
SEED = int(sys.argv[2])
N = int(sys.argv[3])
NAMES = list("xyab")


def run_iceblood(stmts):
    p = subprocess.run(
        [B, "--no-init", stmts],
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    if p.returncode != 0:
        return None, p.stderr.strip()
    return list(csv.reader(io.StringIO(p.stdout))), ""


def run_duckdb(stmts):
    con = duckdb.connect()
    try:
        res = con.execute(stmts)
        rows = res.fetchall()
        cols = [d[0] for d in res.description] if res.description else []
        out = [cols]
        for r in rows:
            row = []
            for v in r:
                if v is None:
                    row.append("NULL")
                elif isinstance(v, str):
                    row.append(v)
                else:
                    row.append(con.execute("SELECT CAST(? AS VARCHAR)", [v]).fetchone()[0])
            out.append(row)
        return out, ""
    except duckdb.Error as e:
        return None, str(e)


def last_rows(csv_rows, n):
    if csv_rows is None:
        return None
    return csv_rows[-n:] if n > 0 else []


def check_pair(label, macro_sql, expanded_sql, check_duckdb=True):
    got, gerr = run_iceblood(macro_sql)
    want_ib, ierr = run_iceblood(expanded_sql)
    if got is None:
        return f"FAIL {label}: iceblood macro failed: {gerr[:300]}\n  macro: {macro_sql}"
    if want_ib is None:
        return f"FAIL {label}: iceblood expanded failed: {ierr[:300]}\n  expanded: {expanded_sql}"
    want_rows = want_ib[1:]
    got_rows = last_rows(got, len(want_rows))
    if got_rows != want_rows:
        return f"FAIL {label}: iceblood mismatch\n  macro: {got_rows}\n  exp  : {want_rows}\n  sql  : {macro_sql}"
    if check_duckdb:
        want_d, derr = run_duckdb(expanded_sql)
        if want_d is None:
            return f"FAIL {label}: duckdb expanded failed: {derr[:300]}\n  expanded: {expanded_sql}"
        if got_rows != want_d[1:]:
            return f"FAIL {label}: duckdb mismatch\n  ours : {got_rows}\n  duck : {want_d[1:]}\n  sql  : {macro_sql}"
    return None


def deterministic_cases():
    cases = [
        # Issue #1864 literal examples, in both spellings.
        (
            "issue-1864-named",
            "ATTACH ':memory:' AS lab; USE lab; CREATE TEMP MACRO inc(x) AS x + 1; SELECT list_transform([1,2], inc)",
            "SELECT list_transform([1,2], lambda _p0: _p0 + 1)",
            True,
        ),
        (
            "issue-1864-lambda-parens",
            "ATTACH ':memory:' AS lab; USE lab; CREATE TEMP MACRO adder(n) AS (lambda x: x + n); SELECT list_transform([1,2], adder(3))",
            "SELECT list_transform([1,2], lambda _p0: _p0 + 3)",
            True,
        ),
        (
            "issue-1864-lambda-bare",
            "CREATE TEMP MACRO adder(n) AS lambda x: x + n; SELECT list_transform([1,2], adder(3))",
            "SELECT list_transform([1,2], lambda _p0: _p0 + 3)",
            True,
        ),
        (
            "issue-1864-arrow",
            "SET lambda_syntax='ENABLE_SINGLE_ARROW'; CREATE TEMP MACRO add_arrow(n) AS (x -> x + n); SELECT list_transform([1,2], add_arrow(3))",
            "SELECT list_transform([1,2], lambda _p0: _p0 + 3)",
            True,
        ),
        # Null and empty lists.
        (
            "null-and-empty-lists",
            "CREATE TEMP MACRO inc(x) AS x + 1; CREATE TEMP MACRO is_even(x) AS x % 2 = 0; CREATE TEMP MACRO add2(a, b) AS a + b; CREATE TEMP MACRO adder(n) AS (lambda x: x + n); "
            "SELECT k, list_transform(l, inc), list_transform(l, adder(k)), list_filter(l, is_even), list_reduce(l, add2, 0) "
            "FROM (VALUES (1, NULL::INT[]), (2, []::INT[]), (3, [NULL::INT, 2, 5])) t(k, l) ORDER BY k",
            "SELECT k, list_transform(l, lambda _p0: _p0 + 1), list_transform(l, lambda _p1: _p1 + k), list_filter(l, lambda _p2: _p2 % 2 = 0), list_reduce(l, lambda _p3, _p4: _p3 + _p4, 0) "
            "FROM (VALUES (1, NULL::INT[]), (2, []::INT[]), (3, [NULL::INT, 2, 5])) t(k, l) ORDER BY k",
            True,
        ),
        # Lists of structs and lists of lists.
        (
            "lists-of-structs-and-lists",
            "CREATE TEMP MACRO bump_struct(s) AS {'k': s.k + 1, 'v': s.v || '!'}; "
            "CREATE TEMP MACRO adder(n) AS (lambda x: x + n); "
            "CREATE TEMP MACRO add_each(n) AS (lambda xs: list_transform(xs, adder(n))); "
            "SELECT list_transform([{'k': 1, 'v': 'a'}, {'k': 2, 'v': 'b'}], bump_struct), list_transform([[1, 2], [], [3]], add_each(x)) FROM (SELECT 10 AS x)",
            "SELECT list_transform([{'k': 1, 'v': 'a'}, {'k': 2, 'v': 'b'}], lambda _s: {'k': _s.k + 1, 'v': _s.v || '!'}), "
            "list_transform([[1, 2], [], [3]], lambda _xs: list_transform(_xs, lambda _e: _e + x)) FROM (SELECT 10 AS x)",
            True,
        ),
        # Collated texts.
        (
            "collated-texts",
            "CREATE TEMP MACRO is_a(s) AS s = 'a'; CREATE TEMP MACRO eq_to(t) AS (lambda s: s = t); "
            "SELECT list_filter(['A' COLLATE NOCASE, 'b' COLLATE NOCASE, 'a' COLLATE NOCASE], is_a), "
            "list_filter(['A' COLLATE NOCASE, 'b' COLLATE NOCASE], eq_to(s)) FROM (SELECT 'a' AS s)",
            "SELECT list_filter(['A' COLLATE NOCASE, 'b' COLLATE NOCASE, 'a' COLLATE NOCASE], lambda _s: _s = 'a'), "
            "list_filter(['A' COLLATE NOCASE, 'b' COLLATE NOCASE], lambda _s2: _s2 = s) FROM (SELECT 'a' AS s)",
            True,
        ),
        # GROUP BY and window contexts.
        (
            "group-by-and-window",
            "CREATE TEMP MACRO inc(x) AS x + 1; CREATE TEMP MACRO adder(n) AS (lambda x: x + n); "
            "SELECT g, list_transform(list(v ORDER BY v), inc), list_transform(list(v ORDER BY v), adder(sum(v)::INT)), "
            "list_transform([g], adder(count(*) OVER ()::INT)) "
            "FROM (VALUES (1, 10), (1, 20), (2, 30)) t(g, v) GROUP BY g ORDER BY g",
            "SELECT g, list_transform(list(v ORDER BY v), lambda _a: _a + 1), list_transform(list(v ORDER BY v), lambda _b: _b + sum(v)::INT), "
            "list_transform([g], lambda _c: _c + count(*) OVER ()::INT) "
            "FROM (VALUES (1, 10), (1, 20), (2, 30)) t(g, v) GROUP BY g ORDER BY g",
            True,
        ),
        # Prepared statements.
        (
            "prepared-statement",
            "CREATE TEMP MACRO inc(x) AS x + 1; CREATE TEMP MACRO adder(n) AS (lambda x: x + n); "
            "PREPARE q AS SELECT list_transform($1::INT[], inc), list_transform($1::INT[], adder($2::INT)); "
            "EXECUTE q([1, 2, 3], 5)",
            "SELECT list_transform([1, 2, 3], lambda _a: _a + 1), list_transform([1, 2, 3], lambda _b: _b + 5)",
            True,
        ),
        # Temp views.
        (
            "temp-view",
            "CREATE TEMP MACRO inc(x) AS x + 1; CREATE TEMP MACRO adder(n) AS (lambda x: x + n); "
            "CREATE TEMP VIEW v AS SELECT k, list_transform(l, inc) AS a, list_transform(l, adder(k)) AS b FROM (VALUES (10, [1, 2]), (20, [3])) t(k, l); "
            "SELECT k, a, b FROM v ORDER BY k",
            "SELECT k, list_transform(l, lambda _a: _a + 1) AS a, list_transform(l, lambda _b: _b + k) AS b FROM (VALUES (10, [1, 2]), (20, [3])) t(k, l) ORDER BY k",
            True,
        ),
        # DO blocks (iceblood-only comparison against hand-expanded SQL, since DuckDB has no DO blocks).
        (
            "do-block",
            "CREATE TEMP TABLE out_tbl(k INT, r INT[]); "
            "CREATE TEMP MACRO inc(x) AS x + 1; "
            "CREATE TEMP MACRO adder(n) AS (lambda x: x + n); "
            "DO $$ DECLARE n INT := 5; BEGIN "
            "INSERT INTO out_tbl VALUES (1, list_transform([1, 2], inc)); "
            "INSERT INTO out_tbl VALUES (2, list_transform([1, 2], adder(n))); "
            "END $$; "
            "SELECT k, r FROM out_tbl ORDER BY k",
            "SELECT 1 AS k, list_transform([1, 2], lambda _a: _a + 1) AS r UNION ALL SELECT 2, list_transform([1, 2], lambda _b: _b + 5) ORDER BY k",
            True,
        ),
    ]
    bad = []
    for label, msql, esql, duck in cases:
        err = check_pair(label, msql, esql, duck)
        if err:
            bad.append(err)
    return len(cases), bad


def gen_random_case(seed):
    R = random.Random(seed)
    fresh = [0]

    def fvar(prefix="_v"):
        fresh[0] += 1
        return f"{prefix}{fresh[0]}"

    # Macros with intentionally colliding parameter names from x, y, a, b.
    c1 = R.randint(1, 7)
    c2 = R.randint(1, 7)
    c3 = R.randint(1, 7)
    p1 = R.choice(NAMES)
    p2, p3 = R.sample(NAMES, 2)
    lp1 = R.choice(NAMES)
    lp2, lp3 = R.sample(NAMES, 2)
    use_arrow = R.random() < 0.35
    use_parens = R.random() < 0.5

    def lam_def(params, body):
        if use_arrow:
            lhs = params[0] if len(params) == 1 else "(" + ", ".join(params) + ")"
            s = f"{lhs} -> {body}"
        else:
            s = f"lambda {', '.join(params)}: {body}"
        return f"({s})" if use_parens else s

    defs = []
    if use_arrow:
        defs.append("SET lambda_syntax = 'ENABLE_SINGLE_ARROW'")

    # m_inc(p1, d := c1): named unary macro with default (must never take index)
    defs.append(f"CREATE TEMP MACRO m_inc({p1}, d := {c1}) AS ({p1} * 2 + d)")
    # m_idx(p2, p3): named binary macro (gets elem and index in transform/filter; acc and elem in reduce)
    defs.append(f"CREATE TEMP MACRO m_idx({p2}, {p3}) AS ({p2} + {p3} * {c2})")
    # m_filt(p1): named filter macro
    defs.append(f"CREATE TEMP MACRO m_filt({p1}) AS ({p1} > {c3})")
    # m_add(n): lambda-returning macro whose lambda param collides with NAMES
    mp = R.choice(NAMES)
    while mp == lp1:
        mp = R.choice(NAMES)
    defs.append(f"CREATE TEMP MACRO m_add({mp}) AS {lam_def([lp1], f'{lp1} + {mp}')}")
    # m_wrap(n): macro returning m_add(n + c1)
    defs.append(f"CREATE TEMP MACRO m_wrap({mp}) AS m_add({mp} + {c1})")
    # m_filt_gt(n): lambda-returning predicate macro
    defs.append(f"CREATE TEMP MACRO m_filt_gt({mp}) AS {lam_def([lp1], f'{lp1} >= {mp}')}")
    # m_fold(n): lambda-returning reducer macro
    mp_f = next(ch for ch in NAMES if ch not in (lp2, lp3))
    defs.append(f"CREATE TEMP MACRO m_fold({mp_f}) AS {lam_def([lp2, lp3], f'{lp2} + {lp3} + {mp_f}')}")

    cols = R.sample(NAMES, 2)
    col0, col1 = cols[0], cols[1]
    rows = []
    for k in range(1, 5):
        if k == 1:
            lst = "NULL::INT[]"
        elif k == 2:
            lst = "[]::INT[]"
        else:
            vals = [str(R.randint(0, 9)) if R.random() > 0.15 else "NULL::INT" for _ in range(R.randint(1, 4))]
            lst = "[" + ", ".join(vals) + "]::INT[]"
        rows.append(f"({k}, {R.randint(1, 9)}, {R.randint(1, 9)}, {lst})")
    tbl = f"(VALUES {', '.join(rows)}) t(k, {col0}, {col1}, l)"

    tr_fn = R.choice(["list_transform", "array_transform", "list_apply", "apply"])
    fl_fn = R.choice(["list_filter", "array_filter", "filter"])
    rd_fn = R.choice(["list_reduce", "array_reduce", "reduce"])

    # Build paired (macro_expr, expanded_expr) expressions.
    e1_m = f"{tr_fn}(l, m_inc)"
    v = fvar()
    e1_e = f"{tr_fn}(l, lambda {v}: ({v} * 2 + {c1}))"

    e2_m = f"{tr_fn}(l, m_idx)"
    v1, v2 = fvar(), fvar()
    e2_e = f"{tr_fn}(l, lambda {v1}, {v2}: ({v1} + {v2} * {c2}))"

    e3_m = f"{tr_fn}(l, m_add({col0}))"
    v = fvar()
    e3_e = f"{tr_fn}(l, lambda {v}: ({v} + {col0}))"

    e4_m = f"{tr_fn}({fl_fn}(l, m_filt_gt({col1})), m_wrap({col0}))"
    va, vb = fvar(), fvar()
    e4_e = f"{tr_fn}({fl_fn}(l, lambda {va}: ({va} >= {col1})), lambda {vb}: ({vb} + ({col0} + {c1})))"

    # Nested lambda with colliding outer parameter name.
    outer_p = lp1
    v_out, v_in = fvar(), fvar()
    e5_m = f"list_transform([{col0}, {col1}], lambda {outer_p}: list_transform(l, m_add({outer_p})))"
    e5_e = f"list_transform([{col0}, {col1}], lambda {v_out}: list_transform(l, lambda {v_in}: ({v_in} + {v_out})))"

    # Reduce with named binary macro and lambda-returning reducer.
    va, vb = fvar(), fvar()
    e6_m = f"{rd_fn}({fl_fn}(l, m_filt), m_idx, 0)"
    vc = fvar()
    e6_e = f"{rd_fn}({fl_fn}(l, lambda {vc}: ({vc} > {c3})), lambda {va}, {vb}: ({va} + {vb} * {c2}), 0)"

    va, vb = fvar(), fvar()
    e7_m = f"{rd_fn}(l, m_fold({col0}), 1)"
    e7_e = f"{rd_fn}(l, lambda {va}, {vb}: ({va} + {vb} + {col0}), 1)"

    macro_q = ";\n".join(defs + [f"SELECT k, {e1_m}, {e2_m}, {e3_m}, {e4_m}, {e5_m}, {e6_m}, {e7_m} FROM {tbl} ORDER BY k"])
    exp_q = f"SELECT k, {e1_e}, {e2_e}, {e3_e}, {e4_e}, {e5_e}, {e6_e}, {e7_e} FROM {tbl} ORDER BY k"
    return check_pair(f"seed-{seed}", macro_q, exp_q, True)


det_n, bad = deterministic_cases()
with F.ThreadPoolExecutor(4) as ex:
    for err in ex.map(gen_random_case, range(SEED * 10000, SEED * 10000 + N)):
        if err:
            bad.append(err)

for b in bad[:8]:
    print(b)
print(f"macro_lambdas {det_n + N} bad {len(bad)}")
sys.exit(1 if bad else 0)
