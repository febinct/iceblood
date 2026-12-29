"""Differential test of fixed-length lists (T[N]) against DuckDB 2.0.1.

Usage: python3 tests/types/fixed_lists.py BINARY [SEED [N]]
Exits 0 when every check passes, 1 otherwise."""
import os
import random
import shutil
import sys
import tempfile

BINARY = sys.argv[1]
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 1
N = int(sys.argv[3]) if len(sys.argv) > 3 else 10

os.environ["ICEBLOOD_BINARY"] = BINARY
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "../../python/src"))
import duckdb
import iceblood


def qstr(s):
    return "'" + s.replace("'", "''") + "'"


def duck_eval(con, sql):
    try:
        cur = con.execute(sql)
        if cur.description is None:
            return ("OK", [])
        stripped = sql.lstrip().lower()
        if stripped.startswith(("select", "with", "values", "from", "(")):
            cols = len(cur.description)
            names = [f"c{i}" for i in range(cols)]
            proj = ", ".join(
                f"typeof({n}), coalesce({n}::varchar, chr(0))" for n in names
            )
            wrapped = f"select {proj} from ({sql}) _t({', '.join(names)})"
            raw = con.execute(wrapped).fetchall()
            types = [r[2 * i] for r in raw[:1] for i in range(cols)] if raw else None
            rows = [
                tuple("NULL" if r[2 * i + 1] == "\0" else r[2 * i + 1] for i in range(cols))
                for r in raw
            ]
            return (types, rows)
        rows = [tuple("NULL" if v is None else str(v) for v in r) for r in cur.fetchall()]
        return (None, rows)
    except duckdb.Error as e:
        return ("ERR", str(e).splitlines()[0])


def ice_eval(con, sql):
    try:
        stripped = sql.lstrip().lower()
        if stripped.startswith(("select", "with", "values", "from", "(")):
            res = con.execute(sql)
            cols = len(res.description)
            names = [f"c{i}" for i in range(cols)]
            proj = ", ".join(
                f"typeof({n}), coalesce({n}::varchar, chr(0))" for n in names
            )
            wrapped = f"select {proj} from ({sql}) _t({', '.join(names)})"
            raw = con.execute(wrapped).fetchall()
            types = [r[2 * i] for r in raw[:1] for i in range(cols)] if raw else None
            rows = [
                tuple("NULL" if r[2 * i + 1] == "\0" else r[2 * i + 1] for i in range(cols))
                for r in raw
            ]
            return (types, rows)
        res = con.execute(sql)
        if res.description is None:
            return ("OK", [])
        rows = [tuple("NULL" if v is None else str(v) for v in r) for r in res.fetchall()]
        return (None, rows)
    except Exception as e:
        return ("ERR", str(e).splitlines()[0])


class Runner:
    def __init__(self, folder):
        self.folder = folder
        self.duck = duckdb.connect()
        self.duck.execute("set threads = 1; set timezone = 'UTC'")
        self.ice = iceblood.connect(folder=os.path.join(folder, "lake"), init=False)
        self.ran = 0
        self.failures = []

    def close(self):
        for c in (self.ice, self.duck):
            try:
                c.close()
            except Exception:
                pass

    def reset_ice(self):
        try:
            self.ice.close()
        except Exception:
            pass
        self.ice = iceblood.connect(folder=os.path.join(self.folder, "lake"), init=False)

    def check(self, label, sql, check_types=True, expect_error=False, unordered=False):
        self.ran += 1
        d = duck_eval(self.duck, sql)
        i = ice_eval(self.ice, sql)
        if isinstance(i[1], str) and ("ended" in i[1] or "closed" in i[1] or "crash" in i[1] or "panic" in i[1]):
            self.failures.append((label, sql, d, i))
            self.reset_ice()
            return
        if expect_error:
            if d[0] != "ERR" or i[0] != "ERR":
                self.failures.append((label + " (expected error)", sql, d, i))
            return
        if d[0] == "ERR" or i[0] == "ERR":
            self.failures.append((label, sql, d, i))
            return
        dt, dr = d
        it, ir = i
        if unordered:
            dr = sorted(dr)
            ir = sorted(ir)
        if dr != ir or (check_types and dt is not None and it is not None and dt != it):
            self.failures.append((label, sql, (dt, dr[:5]), (it, ir[:5])))

    def check_describe(self, label, query_or_table):
        """Compare DESCRIBE column_name and column_type against DuckDB."""
        self.ran += 1
        q = f"DESCRIBE {query_or_table}"
        d = duck_eval(self.duck, q)
        i = ice_eval(self.ice, q)
        if d[0] == "ERR" or i[0] == "ERR":
            self.failures.append((label, q, d, i))
            return
        dc = [(r[0], r[1]) for r in d[1]]
        ic = [(r[0], r[1]) for r in i[1]]
        if dc != ic:
            self.failures.append((label, q, dc, ic))

    def exec_both(self, label, sql, expect_error=False):
        self.ran += 1
        de = None
        ie = None
        try:
            self.duck.execute(sql)
        except duckdb.Error as e:
            de = str(e).splitlines()[0]
        try:
            self.ice.execute(sql)
        except Exception as e:
            ie = str(e).splitlines()[0]
        if expect_error:
            if de is None or ie is None:
                self.failures.append((label + " (expected error)", sql, de, ie))
        elif (de is None) != (ie is None):
            self.failures.append((label, sql, de, ie))


SCALAR_TYPES = [
    ("TINYINT", lambda rng: f"{rng.randint(-20, 20)}::TINYINT"),
    ("SMALLINT", lambda rng: f"{rng.randint(-200, 200)}::SMALLINT"),
    ("INTEGER", lambda rng: f"{rng.randint(-1000, 1000)}::INTEGER"),
    ("BIGINT", lambda rng: f"{rng.randint(-100000, 100000)}::BIGINT"),
    ("FLOAT", lambda rng: f"{rng.choice([-2.5, -0.5, 0.0, 0.25, 1.5, 3.75])}::FLOAT"),
    ("DOUBLE", lambda rng: f"{rng.choice([-2.5, -0.5, 0.0, 0.25, 1.5, 3.75])}::DOUBLE"),
    ("DECIMAL(9,2)", lambda rng: f"{rng.choice(['-12.34', '0.00', '1.50', '42.99'])}::DECIMAL(9,2)"),
    ("BOOLEAN", lambda rng: rng.choice(["true", "false"])),
    ("VARCHAR", lambda rng: qstr(rng.choice(["a", "bb", "café", "x'y", ""]))),
    ("DATE", lambda rng: f"DATE {qstr(rng.choice(['2020-01-01', '2024-06-15', '1999-12-31']))}"),
]


def gen_elem(rng, typ_name, gen_fn, allow_null=True):
    if allow_null and rng.random() < 0.2:
        return f"NULL::{typ_name}"
    return gen_fn(rng)


def gen_fixed_list(rng, typ_name, gen_fn, length, allow_outer_null=True):
    if allow_outer_null and rng.random() < 0.15:
        return f"NULL::{typ_name}[{length}]"
    elems = [gen_elem(rng, typ_name, gen_fn) for _ in range(length)]
    return f"[{', '.join(elems)}]::{typ_name}[{length}]"


def gen_nested_fixed(rng, typ_name, gen_fn, inner_n, outer_n):
    if rng.random() < 0.15:
        return f"NULL::{typ_name}[{inner_n}][{outer_n}]"
    items = [gen_fixed_list(rng, typ_name, gen_fn, inner_n, allow_outer_null=True) for _ in range(outer_n)]
    return f"[{', '.join(items)}]::{typ_name}[{inner_n}][{outer_n}]"


def run_round(runner, rng, ridx):
    # Pick random element type (including ENUM every few rounds) and lengths.
    use_enum = (ridx % 3 == 0)
    if use_enum:
        labels = [f"z_{ridx}", f"a_{ridx}", "café", "it's"]
        rng.shuffle(labels)
        enum_sql = "ENUM(" + ", ".join(qstr(x) for x in labels) + ")"
        typ_name = enum_sql
        gen_fn = lambda r, ls=labels, es=enum_sql: f"{qstr(r.choice(ls))}::{es}"
        alt_typ = None
    else:
        typ_name, gen_fn = rng.choice(SCALAR_TYPES)
        alt_typ = "BIGINT" if typ_name in ("TINYINT", "SMALLINT", "INTEGER") else (
            "DOUBLE" if typ_name == "FLOAT" else "VARCHAR"
        )

    n = rng.randint(1, 4)
    m = rng.randint(1, 3)
    ft = f"{typ_name}[{n}]"
    ft2 = f"{typ_name}[{n}][{m}]"

    # Build 4 sample fixed-length lists (at least 2 non-null) plus a NULL row.
    v0 = gen_fixed_list(rng, typ_name, gen_fn, n, allow_outer_null=False)
    v1 = gen_fixed_list(rng, typ_name, gen_fn, n, allow_outer_null=False)
    v2 = gen_fixed_list(rng, typ_name, gen_fn, n, allow_outer_null=True)
    w0 = gen_nested_fixed(rng, typ_name, gen_fn, n, m)
    w1 = gen_nested_fixed(rng, typ_name, gen_fn, n, m)

    # 1. Producers: cast, array_value, session type, nested lists.
    av_args = ", ".join(gen_elem(rng, typ_name, gen_fn, allow_null=(k > 0)) for k in range(n))
    prod_q = f"SELECT {v0} AS a, array_value({av_args}) AS b, {w0} AS c, NULL::{ft} AS d, [{v0}, {v1}] AS e"
    runner.check(f"r{ridx}_producers", prod_q)
    runner.check_describe(f"r{ridx}_describe_producers", prod_q)

    # Session type made of fixed-length list.
    tname = f"ft_{ridx}"
    runner.exec_both(f"r{ridx}_create_type", f"CREATE OR REPLACE TYPE {tname} AS {ft}")
    runner.check(f"r{ridx}_session_type", f"SELECT {v0}::{tname} AS a, [{v0}, {v1}]::{tname}[] AS b")
    runner.check_describe(f"r{ridx}_describe_session_type", f"SELECT {v0}::{tname} AS a")

    # Wrong length cast fails loudly; try_cast returns NULL with fixed-length type.
    bad_elems = ", ".join(gen_elem(rng, typ_name, gen_fn, allow_null=False) for _ in range(n + 1))
    runner.check(f"r{ridx}_bad_len_cast", f"SELECT [{bad_elems}]::{ft}", expect_error=True)
    runner.check(f"r{ridx}_try_cast_bad", f"SELECT try_cast([{bad_elems}] AS {ft}) AS x")

    # 2. Keepers: CTE, subquery, join, aggregates, window, struct, map, list, CASE, COALESCE, UNION, VALUES.
    cte = f"WITH src(i, x, w) AS (VALUES (1, {v0}, {w0}), (2, {v1}, {w1}), (3, {v2}, NULL::{ft2}), (4, NULL::{ft}, NULL::{ft2}))"
    runner.check(
        f"r{ridx}_proj_subq",
        f"{cte} SELECT s.i, s.x, s.w, s.w[1] AS elem FROM (SELECT i, x, w FROM src) s ORDER BY s.i",
    )
    runner.check_describe(
        f"r{ridx}_describe_subq",
        f"{cte} SELECT s.x, s.w, s.w[1] AS elem FROM (SELECT x, w FROM src) s",
    )
    runner.check(
        f"r{ridx}_aggs",
        f"{cte} SELECT first(x ORDER BY i), any_value(x ORDER BY i), min(x), max(x), arg_max(x, i), list(x ORDER BY i) FROM src",
    )
    runner.check(
        f"r{ridx}_windows",
        f"{cte} SELECT i, first_value(x) OVER (ORDER BY i), lag(x) OVER (ORDER BY i) FROM src ORDER BY i",
    )
    runner.check(
        f"r{ridx}_containers",
        f"{cte} SELECT {{'k': x}} AS st, {{'k': x}}.k AS sf, MAP {{x: i}} AS mk, map_keys(MAP {{x: i}}) AS mks, map_values(MAP {{i: x}}) AS mvs, [x, NULL] AS ls, ([x, x])[1] AS le FROM src WHERE i = 1",
    )
    runner.check_describe(
        f"r{ridx}_describe_containers",
        f"{cte} SELECT {{'k': x}} AS st, MAP {{x: i}} AS mk, map_keys(MAP {{x: i}}) AS mks, [x, NULL] AS ls FROM src",
    )
    runner.check(
        f"r{ridx}_case_coalesce",
        f"{cte} SELECT CASE WHEN i = 1 THEN x ELSE {v1} END AS c1, CASE WHEN i = 1 THEN x END AS c2, COALESCE(NULL::{ft}, x) AS c3, COALESCE(x, {v1}) AS c4 FROM src ORDER BY i",
    )
    runner.check(
        f"r{ridx}_union_values",
        f"SELECT x FROM (SELECT {v0} AS x UNION ALL SELECT {v1} UNION ALL SELECT NULL::{ft}) ORDER BY x NULLS LAST",
    )
    runner.check(
        f"r{ridx}_union_distinct",
        f"SELECT x FROM (SELECT {v0} AS x UNION SELECT {v1}) ORDER BY x NULLS LAST",
    )
    runner.check(
        f"r{ridx}_join",
        f"{cte} SELECT a.i, b.i, a.x FROM src a JOIN src b ON a.x = b.x ORDER BY a.i, b.i",
    )

    # 3. Tables: CREATE TABLE, INSERT, UPDATE, VIEW, CTAS, ALTER TYPE, DESCRIBE, information_schema.
    tbl = f"fl_t_{ridx}"
    vw = f"fl_v_{ridx}"
    ctas = f"fl_c_{ridx}"
    runner.exec_both(f"r{ridx}_ddl", f"CREATE TABLE {tbl} (id INTEGER, v {ft}, w {ft2})")
    runner.exec_both(
        f"r{ridx}_ins",
        f"INSERT INTO {tbl} VALUES (1, {v0}, {w0}), (2, {v1}, {w1}), (3, NULL, NULL)",
    )
    # Wrong length INSERT fails loudly.
    runner.exec_both(
        f"r{ridx}_ins_bad",
        f"INSERT INTO {tbl} VALUES (4, [{bad_elems}], NULL)",
        expect_error=True,
    )
    runner.check_describe(f"r{ridx}_describe_tbl", tbl)
    runner.check(
        f"r{ridx}_info_schema",
        f"SELECT column_name, data_type FROM information_schema.columns WHERE table_name = {qstr(tbl)} ORDER BY ordinal_position",
    )
    runner.check(f"r{ridx}_select_tbl", f"SELECT id, v, w FROM {tbl} ORDER BY id")

    # UPDATE with valid and invalid lengths.
    runner.exec_both(f"r{ridx}_upd", f"UPDATE {tbl} SET v = {v1} WHERE id = 3")
    runner.exec_both(
        f"r{ridx}_upd_bad",
        f"UPDATE {tbl} SET v = [{bad_elems}] WHERE id = 1",
        expect_error=True,
    )
    runner.check(f"r{ridx}_after_upd", f"SELECT id, v, w FROM {tbl} ORDER BY id")

    # VIEW over table.
    runner.exec_both(f"r{ridx}_view", f"CREATE VIEW {vw} AS SELECT id, v, w FROM {tbl}")
    runner.check(f"r{ridx}_select_view", f"SELECT id, v, w FROM {vw} ORDER BY id")
    runner.check_describe(f"r{ridx}_describe_view", vw)

    # CTAS from table.
    runner.exec_both(f"r{ridx}_ctas", f"CREATE TABLE {ctas} AS SELECT id, v, w FROM {tbl}")
    runner.check_describe(f"r{ridx}_describe_ctas", ctas)
    runner.check(f"r{ridx}_select_ctas", f"SELECT id, v, w FROM {ctas} ORDER BY id")
    runner.exec_both(
        f"r{ridx}_ctas_ins_bad",
        f"INSERT INTO {ctas} VALUES (9, [{bad_elems}], NULL)",
        expect_error=True,
    )

    # ALTER TABLE ALTER COLUMN TYPE (when non-enum).
    if alt_typ is not None:
        runner.exec_both(f"r{ridx}_alter", f"ALTER TABLE {ctas} ALTER COLUMN v TYPE {alt_typ}[{n}]")
        runner.check_describe(f"r{ridx}_describe_alter", ctas)
        runner.check(f"r{ridx}_select_alter", f"SELECT id, v FROM {ctas} ORDER BY id")

    runner.exec_both(f"r{ridx}_drop_v", f"DROP VIEW {vw}")
    runner.exec_both(f"r{ridx}_drop_c", f"DROP TABLE {ctas}")
    runner.exec_both(f"r{ridx}_drop_t", f"DROP TABLE {tbl}")


def run_cross_product_and_explain(runner):
    # array_cross_product checks against DuckDB 2.0.1.
    for q in [
        "SELECT array_cross_product([1, 0, 0]::FLOAT[3], [0, 1, 0]::FLOAT[3])",
        "SELECT array_cross_product([1, 2, 3]::DOUBLE[3], [4, 5, 6]::DOUBLE[3])",
        "SELECT array_cross_product([1, 2, 3]::FLOAT[3], [4, 5, 6]::DOUBLE[3])",
        "SELECT array_cross_product([1, 2, 3]::FLOAT[], [4, 5, 6]::FLOAT[])",
        "SELECT array_cross_product([1, 2, 3], [4, 5, 6])",
        "SELECT array_cross_product(NULL, [1, 2, 3]::FLOAT[3])",
        "SELECT array_cross_product([1, 2, 3]::DOUBLE[3], NULL)",
    ]:
        runner.check("cross_product", q)

    # Intentional lenient behavior (iceblood-only): mixtures drop to plain list,
    # CTAS drops lengths inside structs/maps or >3 deep, list droppers drop outer length.
    ice = runner.ice
    for label, q, want_type in [
        ("mix_coalesce_len", "SELECT typeof(COALESCE([1, 2]::INT[2], [3, 4, 5]::INT[3]))", "INTEGER[]"),
        ("mix_coalesce_plain", "SELECT typeof(COALESCE([1, 2]::INT[2], [3, 4]::INT[]))", "INTEGER[]"),
        ("mix_union", "SELECT typeof(a) FROM (SELECT [1, 2]::INT[2] a UNION ALL SELECT [3, 4, 5]::INT[3]) LIMIT 1", "INTEGER[]"),
        ("mix_values", "SELECT typeof(a) FROM (VALUES ([1, 2]::INT[2]), ([3, 4, 5]::INT[3])) t(a) LIMIT 1", "INTEGER[]"),
        ("mix_list_lit", "SELECT typeof([[1, 2]::INT[2], [3, 4, 5]::INT[3]])", "INTEGER[][]"),
        ("drop_sort", "SELECT typeof(list_sort([2, 1]::INT[2]))", "INTEGER[]"),
        ("drop_slice", "SELECT typeof(list_slice([1, 2]::INT[2], 1, 1))", "INTEGER[]"),
        ("drop_concat", "SELECT typeof([1, 2]::INT[2] || [3, 4]::INT[2])", "INTEGER[]"),
        ("drop_filter", "SELECT typeof(list_filter([1, 2]::INT[2], lambda x: x > 1))", "INTEGER[]"),
        ("drop_repeat", "SELECT typeof(repeat([1, 2]::INT[2], 2))", "INTEGER[]"),
        ("drop_flatten", "SELECT typeof(flatten([[1, 2]::INT[2]]))", "INTEGER[]"),
    ]:
        runner.ran += 1
        got = ice.execute(q).fetchall()[0][0]
        if got != want_type:
            runner.failures.append((label, q, want_type, got))

    # EXPLAIN parity: vector search and join on FLOAT[3] vs FLOAT[].
    ice.execute("CREATE TABLE fl_vf (id INTEGER, v FLOAT[3])")
    ice.execute("CREATE TABLE fl_vp (id INTEGER, v FLOAT[])")
    ice.execute("CREATE TABLE fl_vq (id INTEGER, v FLOAT[])")
    rows = ", ".join(f"({k}, [{float(k)}, {float(k + 1)}, {float(k + 2)}])" for k in range(1, 20))
    for tbl in ("fl_vf", "fl_vp", "fl_vq"):
        ice.execute(f"INSERT INTO {tbl} VALUES {rows}")
    for q_f, q_p, label in [
        (
            "EXPLAIN SELECT id FROM fl_vf ORDER BY v <-> [1.0, 2.0, 3.0] LIMIT 2",
            "EXPLAIN SELECT id FROM fl_vp ORDER BY v <-> [1.0, 2.0, 3.0] LIMIT 2",
            "explain_vector_search",
        ),
        (
            "EXPLAIN SELECT a.id FROM fl_vf a JOIN fl_vp b ON a.v = b.v",
            "EXPLAIN SELECT a.id FROM fl_vq a JOIN fl_vp b ON a.v = b.v",
            "explain_join_mixed",
        ),
        (
            "EXPLAIN SELECT a.id FROM fl_vf a JOIN fl_vf b ON a.v = b.v",
            "EXPLAIN SELECT a.id FROM fl_vp a JOIN fl_vp b ON a.v = b.v",
            "explain_join_same",
        ),
    ]:
        runner.ran += 1
        pf = [r[1].replace("fl_vf", "T").replace("fl_vp", "U") for r in ice.execute(q_f).fetchall()]
        pp = [r[1].replace("fl_vq", "T").replace("fl_vp", "U" if "fl_vq" in q_p else "T") for r in ice.execute(q_p).fetchall()]
        if pf != pp:
            runner.failures.append((label, q_f, pp, pf))
    for tbl in ("fl_vf", "fl_vp", "fl_vq"):
        ice.execute(f"DROP TABLE {tbl}")


def main():
    rng = random.Random(SEED)
    tmpdir = tempfile.mkdtemp(prefix="fixed_lists_")
    runner = Runner(tmpdir)
    try:
        for ridx in range(N):
            run_round(runner, rng, ridx)
        run_cross_product_and_explain(runner)
    finally:
        runner.close()
        shutil.rmtree(tmpdir, ignore_errors=True)

    print(f"seed={SEED} N={N}: {runner.ran} checks, {len(runner.failures)} failed")
    for label, sql, d, i in runner.failures[:15]:
        print(f"FAIL [{label}]: {sql[:250]}")
        print(f"  expected: {str(d)[:300]}")
        print(f"  got     : {str(i)[:300]}")
    sys.exit(1 if runner.failures else 0)


if __name__ == "__main__":
    main()
