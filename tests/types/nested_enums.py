"""Differential test of ENUMs inside lists, structs, maps and unions against DuckDB.

Usage: python3 tests/types/nested_enums.py BINARY [SEED [N]]
Exits 0 when every query matches DuckDB in both values and types, 1 otherwise."""
import csv
import io
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile

BINARY = sys.argv[1]
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 1
N = int(sys.argv[3]) if len(sys.argv) > 3 else 10

os.environ["ICEBLOOD_BINARY"] = BINARY
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "../../python/src"))
import duckdb
import iceblood

NON_ASCII = ["café", "naïve", "αβγ", "日本語", "über", "Ωmega", "雪", "λx"]
QUOTED = ["a'b", "it's", "x''y", "a, b", "lead ", " trail", "a:b", "k=v", "[x]", "{y}"]


def qstr(s):
    return "'" + s.replace("'", "''") + "'"


def enum_sql(names):
    return "ENUM(" + ", ".join(qstr(n) for n in names) + ")"


def make_enum(rng, size, tag):
    """Build an ENUM with `size` distinct names in non-alphabetical order, including quotes and non-ASCII."""
    pool = []
    if size >= 2:
        pool.extend([rng.choice(NON_ASCII), rng.choice(QUOTED)])
    # Reverse-ordered ASCII labels plus random suffixes so declaration order disagrees with alphabetical order.
    k = 0
    while len(pool) < size:
        cand = f"z{tag}_{size - len(pool):03d}_{k}" if k % 2 == 0 else f"a{tag}_{k:03d}"
        k += 1
        if cand not in pool:
            pool.append(cand)
    pool = pool[:size]
    # Keep deterministic non-alphabetical shuffle.
    rng.shuffle(pool)
    if size >= 2 and pool == sorted(pool):
        pool[0], pool[-1] = pool[-1], pool[0]
    return pool


def duck_eval(con, sql):
    """Return (types, rows_as_text) or ('ERR', msg) from DuckDB."""
    try:
        cur = con.execute(sql)
        if cur.description is None:
            return ("OK", [])
        cols = len(cur.description)
        names = [f"c{i}" for i in range(cols)]
        # Wrap query to fetch both typeof and varchar representation reliably without Python type ambiguity.
        # Only wrap SELECT/WITH/VALUES/FROM queries.
        stripped = sql.lstrip().lower()
        if stripped.startswith(("select", "with", "values", "from", "(")):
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
        return ("OK", cur.fetchall())
    except duckdb.Error as e:
        return ("ERR", str(e).splitlines()[0])


def ice_eval(con, sql):
    """Return (types, rows_as_text) or ('ERR', msg) from iceblood."""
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
        con.execute(sql)
        return ("OK", [])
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
        try:
            self.ice.close()
        except Exception:
            pass
        try:
            self.duck.close()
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
        if d[0] == "ERR" and i[0] == "ERR":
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
        else:
            if (de is None) != (ie is None):
                self.failures.append((label, sql, de, ie))


def lit_enum(val, etype):
    if val is None:
        return f"NULL::{etype}"
    return f"{qstr(val)}::{etype}"


def gen_value(rng, spec, etypes, depth=0):
    """Generate a SQL expression of the given nested type spec, with occasional NULLs at every level."""
    kind = spec[0]
    if kind == "enum":
        idx = spec[1]
        names, et = etypes[idx]
        if rng.random() < 0.18:
            return f"NULL::{et}"
        return lit_enum(rng.choice(names), et)
    if kind == "int":
        if rng.random() < 0.18:
            return "NULL::INTEGER"
        return f"{rng.randint(-5, 10)}::INTEGER"
    if kind == "list":
        sub = spec[1]
        if rng.random() < 0.12:
            return f"NULL::{spec_sql(spec, etypes)}"
        n = rng.choice([0, 1, 2, 3])
        if n == 0:
            return f"[]::{spec_sql(spec, etypes)}"
        elems = [gen_value(rng, sub, etypes, depth + 1) for _ in range(n)]
        return "[" + ", ".join(elems) + "]"
    if kind == "struct":
        fields = spec[1]
        if rng.random() < 0.12:
            return f"NULL::{spec_sql(spec, etypes)}"
        parts = [f"{qstr(fn)}: {gen_value(rng, fs, etypes, depth + 1)}" for fn, fs in fields]
        return "{" + ", ".join(parts) + "}"
    if kind == "map":
        kspec, vspec = spec[1], spec[2]
        if rng.random() < 0.12:
            return f"NULL::{spec_sql(spec, etypes)}"
        n = rng.choice([0, 1, 2, 3])
        if n == 0:
            return f"MAP([], [])::{spec_sql(spec, etypes)}"
        # Ensure non-null distinct keys.
        kvals = []
        seen = set()
        for _ in range(n * 4):
            if len(kvals) == n:
                break
            if kspec[0] == "enum":
                names, et = etypes[kspec[1]]
                v = rng.choice(names)
                if v in seen:
                    continue
                seen.add(v)
                kvals.append(lit_enum(v, et))
            else:
                v = rng.randint(1, 20)
                if v in seen:
                    continue
                seen.add(v)
                kvals.append(f"{v}::INTEGER")
        if not kvals:
            return f"MAP([], [])::{spec_sql(spec, etypes)}"
        vvals = [gen_value(rng, vspec, etypes, depth + 1) for _ in kvals]
        return f"MAP([{', '.join(kvals)}], [{', '.join(vvals)}])"
    if kind == "union":
        members = spec[1]
        usql = spec_sql(spec, etypes)
        if rng.random() < 0.12:
            return f"NULL::{usql}"
        mname, mspec = rng.choice(members)
        val = gen_value(rng, mspec, etypes, depth + 1)
        return f"union_value({mname} := {val})::{usql}"
    raise ValueError(kind)


def spec_sql(spec, etypes):
    kind = spec[0]
    if kind == "enum":
        return etypes[spec[1]][1]
    if kind == "int":
        return "INTEGER"
    if kind == "list":
        return f"{spec_sql(spec[1], etypes)}[]"
    if kind == "struct":
        return "STRUCT(" + ", ".join(f"{fn} {spec_sql(fs, etypes)}" for fn, fs in spec[1]) + ")"
    if kind == "map":
        return f"MAP({spec_sql(spec[1], etypes)}, {spec_sql(spec[2], etypes)})"
    if kind == "union":
        return "UNION(" + ", ".join(f"{mn} {spec_sql(ms, etypes)}" for mn, ms in spec[1]) + ")"
    raise ValueError(kind)


def random_specs(rng):
    """Build 2- and 3-deep nested specs mixing lists, structs, maps and unions."""
    e0 = ("enum", 0)
    e1 = ("enum", 1)
    int_t = ("int",)
    candidates = [
        ("list", e0),
        ("list", ("list", e0)),
        ("struct", [("a", e0), ("b", ("list", e1))]),
        ("list", ("struct", [("k", e0), ("n", int_t)])),
        ("map", e0, ("list", e1)),
        ("map", e0, ("struct", [("x", e0), ("y", int_t)])),
        ("struct", [("m", ("map", e0, int_t)), ("u", ("union", [("e", e0), ("i", int_t)]))]),
        ("list", ("union", [("e", e0), ("l", ("list", e1)), ("i", int_t)])),
        ("union", [("s", ("struct", [("k", e0), ("v", e1)])), ("a", ("list", e0)), ("i", int_t)]),
        ("list", ("list", ("struct", [("k", e0)]))),
    ]
    rng.shuffle(candidates)
    return candidates


def run_round(runner, rng, ridx, tmpdir):
    # Pick sizes including small (1..5), medium (6..25), and large (260..300) on some rounds.
    if ridx == 0:
        s0, s1 = 3, 2
    elif ridx == 1:
        s0, s1 = 1, 270
    elif ridx % 4 == 2:
        s0, s1 = rng.randint(258, 300), rng.randint(2, 10)
    else:
        s0, s1 = rng.randint(1, 20), rng.randint(1, 20)

    names0 = make_enum(rng, s0, f"r{ridx}a")
    names1 = make_enum(rng, s1, f"r{ridx}b")
    et0 = enum_sql(names0)
    et1 = enum_sql(names1)
    etypes = [(names0, et0), (names1, et1)]
    # Pick a few sample values (first, last, middle) for focused expressions.
    v0_first, v0_last = names0[0], names0[-1]
    v0_mid = names0[len(names0) // 2]
    v1_first = names1[0]
    bad_val = "__not_in_enum__"

    # 1. Core scalar-to-nested, typeof, ordering, combining, list functions, lambdas, union_tag, hash.
    l_expr = f"[{lit_enum(v0_last, et0)}, {lit_enum(v0_first, et0)}, NULL::{et0}, {lit_enum(v0_mid, et0)}]"
    s_expr = f"{{'k': {lit_enum(v0_last, et0)}, 'v': {lit_enum(v0_first, et0)}}}"
    m_expr = f"MAP([{lit_enum(v0_last, et0)}, {lit_enum(v0_first, et0)}], [10, 20])" if v0_last != v0_first else f"MAP([{lit_enum(v0_first, et0)}], [10])"
    u_type = f"UNION(e {et0}, i INTEGER)"
    u_expr = f"({lit_enum(v0_last, et0)})::{u_type}"
    u2_type = "UNION(z INTEGER, a VARCHAR)"

    runner.check("typeof_nested", f"SELECT typeof({l_expr}), typeof({s_expr}), typeof({m_expr}), typeof({u_expr})")
    runner.check("elem_access", f"SELECT ({l_expr})[1], ({s_expr}).k, ({m_expr})[{lit_enum(v0_first, et0)}], ({m_expr})[{qstr(bad_val)}], union_extract({u_expr}, 'e')")
    runner.check("union_tag", f"SELECT union_tag({u_expr}), union_tag(union_value(z := 1)::{u2_type}), union_tag(union_value(z := 1)::{u2_type}) < union_tag(union_value(a := 'x')::{u2_type}), union_tag(NULL::{u_type})")
    runner.check("list_order", f"SELECT list_sort({l_expr}), list_reverse_sort({l_expr}), list_grade_up({l_expr}), list_min({l_expr}), list_max({l_expr}), list_sort(list_distinct({l_expr})), list_unique({l_expr})")
    runner.check("list_ops", f"SELECT list_contains({l_expr}, {qstr(v0_first)}), list_contains({l_expr}, {qstr(bad_val)}), list_position({l_expr}, {qstr(v0_first)}), list_position({l_expr}, {qstr(bad_val)}), list_reverse({l_expr}), list_slice({l_expr}, 1, 2)")
    runner.check("list_resize", f"SELECT list_resize([{lit_enum(v0_first, et0)}], 3, {qstr(v0_last)})")
    runner.check("list_resize_bad", f"SELECT list_resize([{lit_enum(v0_first, et0)}], 3, {qstr(bad_val)})", expect_error=True)
    runner.check("list_aggr", f"SELECT list_aggr({l_expr}, 'min'), list_aggr({l_expr}, 'max'), list_aggr({l_expr}, 'first'), list_aggr({l_expr}, 'string_agg', '|')")
    runner.check("map_ops", f"SELECT map_keys({m_expr}), map_values({m_expr}), map_entries({m_expr}), map_contains({m_expr}, {qstr(v0_first)}), map_contains({m_expr}, {qstr(bad_val)}), map_extract({m_expr}, {qstr(v0_first)}), map_extract({m_expr}, {qstr(bad_val)}), map_extract_value({m_expr}, {qstr(bad_val)})")
    runner.check("struct_ops", f"SELECT struct_insert({s_expr}, w := {lit_enum(v0_mid, et0)}), struct_update({s_expr}, k := {lit_enum(v0_first, et0)}), struct_values({s_expr})")

    # Combining same enum vs different enum vs text
    runner.check("combine_same", f"SELECT [{lit_enum(v0_first, et0)}] || [{lit_enum(v0_last, et0)}], coalesce([{lit_enum(v0_first, et0)}], [{lit_enum(v0_last, et0)}]), list_intersect({l_expr}, [{lit_enum(v0_first, et0)}])")
    runner.check("combine_diff_text", f"SELECT [{lit_enum(v0_first, et0)}, {qstr(bad_val)}], [{lit_enum(v0_first, et0)}, {lit_enum(v1_first, et1)}], coalesce([{lit_enum(v0_first, et0)}], [{qstr(v0_last)}]), [{lit_enum(v0_first, et0)}] || [{qstr(bad_val)}], [{lit_enum(v0_first, et0)}] = [{qstr(v0_first)}], [{lit_enum(v0_first, et0)}] < [{lit_enum(v0_last, et0)}], [{lit_enum(v0_first, et0)}] < [{qstr(v0_last)}]")
    runner.check("list_append_prepend", f"SELECT list_append([{lit_enum(v0_first, et0)}], {lit_enum(v0_last, et0)}), list_append([{lit_enum(v0_first, et0)}], {qstr(bad_val)}), list_prepend({qstr(bad_val)}, [{lit_enum(v0_first, et0)}])")

    # Lambdas
    runner.check("lambdas", f"SELECT list_transform({l_expr}, lambda x: x), list_filter({l_expr}, lambda x: x <= {lit_enum(v0_mid, et0)}), list_reduce({l_expr}, lambda a, y: coalesce(greatest(a, y), a, y)), [x for x in {l_expr} if x is not null]")

    # Casts & invalid checks
    runner.check("cast_bad_list", f"SELECT [{qstr(bad_val)}]::{et0}[]", expect_error=True)
    runner.check("cast_bad_struct", f"SELECT {{'k': {qstr(bad_val)}}}::STRUCT(k {et0})", expect_error=True)
    runner.check("cast_bad_map", f"SELECT MAP([{qstr(bad_val)}], [1])::MAP({et0}, INTEGER)", expect_error=True)
    runner.check("cast_bad_union_text", f"SELECT {qstr(bad_val)}::{u_type}", expect_error=True)
    runner.check("cast_valid_text_to_union_err", f"SELECT {qstr(v0_first)}::{u_type}", expect_error=True)
    runner.check("cast_bad_union_val", f"SELECT union_value(e := {qstr(bad_val)})::{u_type}", expect_error=True)
    runner.check("cast_good_union_val", f"SELECT union_value(e := {qstr(v0_first)})::{u_type}")
    runner.check("try_cast_nested", f"SELECT try_cast([{qstr(v0_first)}, {qstr(bad_val)}] as {et0}[]), try_cast({{'k': {qstr(bad_val)}}} as STRUCT(k {et0})), try_cast(MAP([{qstr(bad_val)}], [1]) as MAP({et0}, INTEGER)), try_cast(union_value(e := {qstr(bad_val)}) as {u_type})")

    # Hash
    runner.check("hash", f"SELECT hash({l_expr}), hash({s_expr}), hash({m_expr}), hash({u_expr}), hash([{lit_enum(v0_last, et0)}]) = hash([{(len(names0) - 1)}::BIGINT])")

    # JSON & VARIANT
    runner.check("json", f"SELECT to_json({l_expr}), to_json({s_expr}), to_json({m_expr}), to_json({u_expr}), ({l_expr})::JSON, ({l_expr})::JSON::{et0}[], ({s_expr})::JSON::STRUCT(k {et0}, v {et0}), ({u_expr})::JSON::{u_type}")
    runner.check("json_bad", f"SELECT '[{json.dumps(bad_val)}]'::JSON::{et0}[]", expect_error=True)
    runner.check("from_json", f"SELECT from_json(({l_expr})::JSON::VARCHAR, {qstr(json.dumps([et0]))}), from_json('[{json.dumps(bad_val)}]', {qstr(json.dumps([et0]))})")
    l_nonnull = f"[{lit_enum(v0_last, et0)}, {lit_enum(v0_first, et0)}, {lit_enum(v0_mid, et0)}]"
    s_with_null = f"{{'k': {lit_enum(v0_last, et0)}, 'v': NULL::{et0}}}"
    runner.check("variant", f"SELECT ({l_nonnull})::VARIANT, (({l_nonnull})::VARIANT)::{et0}[], ({s_expr})::VARIANT, (({s_expr})::VARIANT)::STRUCT(k {et0}, v {et0}), (({s_with_null})::VARIANT)::STRUCT(k {et0}, v {et0}), variant_typeof(({l_expr})::VARIANT)")
    runner.check("variant_bad", f"SELECT (([{qstr(bad_val)}])::VARIANT)::{et0}[]", expect_error=True)

    # 2. Random 2- and 3-deep nested specs through full SQL operator coverage.
    specs = random_specs(rng)[:3]
    for sidx, spec in enumerate(specs):
        tsql = spec_sql(spec, etypes)
        rows = [(i, gen_value(rng, spec, etypes), lit_enum(rng.choice(names0), et0) if rng.random() > 0.15 else f"NULL::{et0}") for i in range(10)]
        # Add copies of a non-null row so GROUP BY / DISTINCT / joins are interesting and mode() has a unique winner.
        nn_x = next((r[1] for r in rows if not r[1].startswith("NULL::")), rows[0][1])
        nn_e = next((r[2] for r in rows if not r[2].startswith("NULL::")), rows[0][2])
        for k in range(10, 15):
            rows.append((k, nn_x, nn_e))
        vals_sql = ", ".join(f"({i}, {v}, {e})" for i, v, e in rows)
        cte = f"WITH t(i, x, e) AS (VALUES {vals_sql})"

        # typeof, text round-trip (skip union text round-trip since DuckDB cannot cast VARCHAR back to UNION(e enum, ...))
        runner.check(f"s{sidx}_typeof", f"{cte} SELECT i, typeof(x), x FROM t ORDER BY i")
        if spec[0] != "union" and not ("UNION(" in tsql):
            runner.check(f"s{sidx}_text_rt", f"{cte} SELECT i, x::VARCHAR::{tsql} IS NOT DISTINCT FROM x, x::VARCHAR FROM t ORDER BY i")
        # Aggregates: list, array_agg, histogram, arg_max, mode, min, max
        runner.check(f"s{sidx}_aggs", f"{cte} SELECT list(x ORDER BY i), array_agg(x ORDER BY i), arg_max(x, i), arg_min(x, i), arg_max(i, x), min(x), max(x), mode(x) FROM t")
        runner.check(f"s{sidx}_scalar_aggs", f"{cte} SELECT list(e ORDER BY i), histogram(e), mode(e), median(e), quantile_disc(e, 0.5), quantile_disc(e, [0.25, 0.75]), arg_max(e, i) FROM t")
        runner.check(f"s{sidx}_hist_nested", f"{cte} SELECT histogram(x) FROM t")
        # GROUP BY, ORDER BY, DISTINCT
        runner.check(f"s{sidx}_groupby", f"{cte} SELECT x, count(*), min(i) FROM t GROUP BY x ORDER BY x NULLS FIRST")
        runner.check(f"s{sidx}_orderby", f"{cte} SELECT i, x FROM t ORDER BY x DESC NULLS LAST, i")
        runner.check(f"s{sidx}_distinct", f"{cte} SELECT DISTINCT x FROM t ORDER BY x NULLS LAST")
        # Joins
        runner.check(f"s{sidx}_join_eq", f"{cte} SELECT a.i, b.i FROM t a JOIN t b ON a.x = b.x ORDER BY a.i, b.i")
        if spec[0] == "union":
            # Avoid DuckDB 2.0.1's Piecewise Merge Join bug on UNION with NULL members; check every pair directly.
            runner.check(f"s{sidx}_join_lt", f"{cte} SELECT a.i, b.i, a.x < b.x FROM t a CROSS JOIN t b ORDER BY a.i, b.i")
        else:
            runner.check(f"s{sidx}_join_lt", f"{cte} SELECT count(*) FROM t a LEFT JOIN t b ON a.x < b.x")
        # Set operations
        runner.check(f"s{sidx}_setops", f"{cte} SELECT x FROM t WHERE i < 6 UNION SELECT x FROM t WHERE i >= 4 ORDER BY x NULLS FIRST")
        runner.check(f"s{sidx}_intersect", f"{cte} SELECT x FROM t WHERE i < 7 INTERSECT SELECT x FROM t WHERE i >= 3 ORDER BY x NULLS FIRST")
        runner.check(f"s{sidx}_except", f"{cte} SELECT x FROM t EXCEPT SELECT x FROM t WHERE i < 3 ORDER BY x NULLS FIRST")
        # UNNEST (if list)
        if spec[0] == "list":
            runner.check(f"s{sidx}_unnest", f"{cte} SELECT i, unnest(x) AS u FROM t ORDER BY i, u NULLS LAST")
            if spec[1][0] == "list":
                runner.check(f"s{sidx}_unnest2", f"{cte} SELECT i, unnest(x, max_depth := 2) AS u FROM t ORDER BY i, u NULLS LAST")
        # Hash & JSON
        runner.check(f"s{sidx}_hash", f"{cte} SELECT i, hash(x) FROM t ORDER BY i")
        runner.check(f"s{sidx}_to_json", f"{cte} SELECT i, to_json(x) FROM t ORDER BY i")

    # 3. COPY TO Parquet / CSV / JSON and read back, plus tables with INSERT / UPDATE / MERGE / ALTER TYPE.
    if ridx < 4:
        tbl = f"t_ne_{ridx}"
        col_list = f"{et0}[]"
        col_struct = f"STRUCT(k {et0}, v INTEGER)"
        col_map = f"MAP({et0}, {et1})"
        col_union = f"UNION(e {et0}, n INTEGER)"
        ddl = f"CREATE TABLE {tbl} (id INTEGER, a {col_list}, s {col_struct}, m {col_map}, u {col_union})"
        runner.exec_both("create_table", ddl)
        v_a1 = f"[{lit_enum(v0_last, et0)}, {lit_enum(v0_first, et0)}, NULL]"
        v_a2 = f"[{lit_enum(v0_first, et0)}]"
        v_s1 = f"{{'k': {lit_enum(v0_last, et0)}, 'v': 1}}"
        v_s2 = f"{{'k': {lit_enum(v0_first, et0)}, 'v': 2}}"
        v_m1 = f"MAP([{lit_enum(v0_last, et0)}], [{lit_enum(v1_first, et1)}])"
        v_m2 = f"MAP([{lit_enum(v0_first, et0)}], [NULL::{et1}])"
        v_u1 = f"({lit_enum(v0_last, et0)})::{col_union}"
        v_u2 = f"(42::INTEGER)::{col_union}"
        runner.exec_both("insert_ok", f"INSERT INTO {tbl} VALUES (1, {v_a1}, {v_s1}, {v_m1}, {v_u1}), (2, {v_a2}, {v_s2}, {v_m2}, {v_u2}), (3, NULL, NULL, NULL, NULL)")
        # Invalid writes must fail in both engines
        runner.exec_both("insert_bad_list", f"INSERT INTO {tbl} VALUES (9, [{qstr(bad_val)}], {v_s1}, {v_m1}, {v_u1})", expect_error=True)
        runner.exec_both("insert_bad_struct", f"INSERT INTO {tbl} VALUES (9, {v_a1}, {{'k': {qstr(bad_val)}, 'v': 1}}, {v_m1}, {v_u1})", expect_error=True)
        runner.exec_both("insert_bad_map", f"INSERT INTO {tbl} VALUES (9, {v_a1}, {v_s1}, MAP([{qstr(bad_val)}], [{lit_enum(v1_first, et1)}]), {v_u1})", expect_error=True)
        runner.check("select_table", f"SELECT id, a, s, m, u, typeof(a), typeof(s), typeof(m), typeof(u), union_tag(u), list_sort(a) FROM {tbl} ORDER BY id")
        # UPDATE
        runner.exec_both("update_ok", f"UPDATE {tbl} SET a = [{qstr(v0_first)}], s = {{'k': {qstr(v0_first)}, 'v': 99}} WHERE id = 1")
        runner.exec_both("update_bad", f"UPDATE {tbl} SET a = [{qstr(bad_val)}] WHERE id = 1", expect_error=True)
        runner.check("after_update", f"SELECT id, a, s, m, u FROM {tbl} ORDER BY id")
        # MERGE
        runner.exec_both(
            "merge_ok",
            f"MERGE INTO {tbl} USING (VALUES (2, [{qstr(v0_last)}], {{'k': {qstr(v0_last)}, 'v': 7}}, {v_m1}, {v_u1}), (4, [{qstr(v0_first)}], {v_s2}, {v_m2}, {v_u2})) src(id, a, s, m, u) ON {tbl}.id = src.id WHEN MATCHED THEN UPDATE SET a = src.a, s = src.s WHEN NOT MATCHED THEN INSERT VALUES (src.id, src.a, src.s, src.m, src.u)",
        )
        runner.check("after_merge", f"SELECT id, a, s, m, u FROM {tbl} ORDER BY id")
        # COPY TO Parquet, CSV, JSON and back
        pq = os.path.join(tmpdir, f"out_{ridx}.parquet")
        cs = os.path.join(tmpdir, f"out_{ridx}.csv")
        js = os.path.join(tmpdir, f"out_{ridx}.json")
        # Run COPY TO on iceblood, read back in both DuckDB and iceblood!
        runner.ice.execute(f"COPY (SELECT id, a, s, m FROM {tbl} ORDER BY id) TO {qstr(pq)} (FORMAT PARQUET)")
        runner.check("copy_parquet_back", f"SELECT id, a, s, m FROM read_parquet({qstr(pq)}) ORDER BY id")
        runner.ice.execute(f"COPY (SELECT id, a, s FROM {tbl} ORDER BY id) TO {qstr(cs)} (FORMAT CSV, HEADER TRUE)")
        runner.check("copy_csv_back", f"SELECT id, a::{col_list}, s::{col_struct} FROM read_csv({qstr(cs)}, header=true) ORDER BY id")
        runner.ice.execute(f"COPY (SELECT id, a, s, m FROM {tbl} ORDER BY id) TO {qstr(js)} (FORMAT JSON)")
        runner.check("copy_json_back", f"SELECT id, a::{col_list}, s::{col_struct} FROM read_json({qstr(js)}) ORDER BY id")
        # COPY INTO (valid and invalid)
        pq_in = os.path.join(tmpdir, f"in_{ridx}.parquet")
        pq_bad = os.path.join(tmpdir, f"bad_{ridx}.parquet")
        runner.duck.execute(f"COPY (SELECT 5 AS id, [{qstr(v0_first)}] AS a, {{'k': {qstr(v0_last)}, 'v': 5}} AS s, MAP([{qstr(v0_first)}], [{qstr(v1_first)}]) AS m) TO {qstr(pq_in)} (FORMAT PARQUET)")
        runner.duck.execute(f"COPY (SELECT 6 AS id, [{qstr(bad_val)}] AS a, {{'k': {qstr(v0_last)}, 'v': 6}} AS s, MAP([{qstr(v0_first)}], [{qstr(v1_first)}]) AS m) TO {qstr(pq_bad)} (FORMAT PARQUET)")
        tbl_c = f"t_cp_{ridx}"
        runner.exec_both("create_cp", f"CREATE TABLE {tbl_c} (id INTEGER, a {col_list}, s {col_struct}, m {col_map})")
        runner.exec_both("copy_from_ok", f"COPY {tbl_c} FROM {qstr(pq_in)} (FORMAT PARQUET)")
        runner.exec_both("copy_from_bad", f"COPY {tbl_c} FROM {qstr(pq_bad)} (FORMAT PARQUET)", expect_error=True)
        runner.check("after_copy_from", f"SELECT id, a, s, m, typeof(a), typeof(s), typeof(m) FROM {tbl_c} ORDER BY id")
        # ALTER COLUMN TYPE (widen to VARCHAR[], then narrow back to ENUM[], and reject invalid narrow)
        runner.exec_both("alter_to_text", f"ALTER TABLE {tbl_c} ALTER COLUMN a TYPE VARCHAR[]")
        runner.check("after_alter_text", f"SELECT id, a, typeof(a) FROM {tbl_c} ORDER BY id")
        runner.exec_both("alter_to_enum", f"ALTER TABLE {tbl_c} ALTER COLUMN a TYPE {col_list}")
        runner.check("after_alter_enum", f"SELECT id, a, typeof(a) FROM {tbl_c} ORDER BY id")
        if len(names0) > 1:
            narrow = enum_sql([names0[1]])
            runner.exec_both("alter_narrow_bad", f"ALTER TABLE {tbl_c} ALTER COLUMN a TYPE {narrow}[]", expect_error=True)
        runner.exec_both("drop_cp", f"DROP TABLE {tbl_c}")
        runner.exec_both("drop_table", f"DROP TABLE {tbl}")


def run_spill_checks(runner, rng, tmpdir):
    """Repeat grouping and sorting with --memory 1 so that they spill to temporary files."""
    names = make_enum(rng, 260, "spill")
    et = enum_sql(names)
    # Build a 25,000-row table with nested ENUM list/struct keys and wide payloads to force spill under --memory 1.
    pq = os.path.join(tmpdir, "spill_src.parquet")
    # Build raw strings in parquet, then cast to nested ENUM inside the query so both engines see identical rows.
    arr = "[" + ", ".join(qstr(n) for n in names) + "]"
    runner.duck.execute(
        f"COPY (SELECT i, {arr}[(i % {len(names)}) + 1] AS e1, {arr}[((i * 7) % {len(names)}) + 1] AS e2, repeat('p', 60) || i::VARCHAR AS pad FROM range(25000) r(i)) TO {qstr(pq)} (FORMAT PARQUET)"
    )
    spill_queries = [
        (
            "spill_group",
            f"SELECT [e1::{et}, e2::{et}] AS k, count(*), min({{'a': e1::{et}, 'b': e2::{et}}}), max(pad) FROM read_parquet({qstr(pq)}) GROUP BY 1 ORDER BY 1 LIMIT 40",
        ),
        (
            "spill_sort",
            f"SELECT {{'a': e1::{et}, 'b': [e2::{et}, e1::{et}]}} AS s, i, pad FROM read_parquet({qstr(pq)}) ORDER BY 1 DESC, i",
        ),
    ]
    spilled = 0
    for label, q in spill_queries:
        runner.ran += 1
        d = duck_eval(runner.duck, q)
        p = subprocess.run(
            [BINARY, "--memory", "1", "--folder", os.path.join(tmpdir, "spill_lake"), q],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if p.returncode != 0:
            runner.failures.append((label, q, d, ("ERR", p.stderr.strip())))
            continue
        got_rows = [tuple(r) or ("",) for r in csv.reader(io.StringIO(p.stdout))][1:]
        if d[0] == "ERR" or d[1] != got_rows:
            runner.failures.append((label, q, (d[0], d[1][:5]), ("OK", got_rows[:5])))
        # Check that it actually spilled.
        ea = subprocess.run(
            [BINARY, "--memory", "1", "--folder", os.path.join(tmpdir, "spill_lake"), "EXPLAIN ANALYZE " + q],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if "written to temporary files" in ea.stdout:
            spilled += 1
    return spilled


def main():
    rng = random.Random(SEED)
    tmpdir = tempfile.mkdtemp(prefix="nested_enums_")
    runner = Runner(tmpdir)
    try:
        for ridx in range(N):
            run_round(runner, rng, ridx, tmpdir)
        spilled = run_spill_checks(runner, rng, tmpdir)
    finally:
        runner.close()
        shutil.rmtree(tmpdir, ignore_errors=True)

    print(f"seed={SEED} N={N}: {runner.ran} queries, {len(runner.failures)} failed, {spilled}/2 spilled")
    for label, sql, d, i in runner.failures[:15]:
        print(f"FAIL [{label}]: {sql[:250]}")
        print(f"  duckdb: {str(d)[:300]}")
        print(f"  ours  : {str(i)[:300]}")
    if spilled == 0:
        print("FAIL: neither spill query spilled to temporary files under --memory 1")
        sys.exit(1)
    sys.exit(1 if runner.failures else 0)


if __name__ == "__main__":
    main()
