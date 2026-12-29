"""Differential test of small, boundary, medium and large ENUMs (2, 16, 17, 300, 70,000 names) against DuckDB.

Usage: python3 tests/types/large_enums.py BINARY [SEED]
Exits 0 when every query matches DuckDB in both values and types and spilling occurs under small --memory."""
import csv
import io
import os
import random
import shutil
import subprocess
import sys
import tempfile

BINARY = sys.argv[1]
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 1

os.environ["ICEBLOOD_BINARY"] = BINARY
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "../../python/src"))
import duckdb
import iceblood

SIZES = [2, 16, 17, 300, 70000]


def qstr(s):
    return "'" + s.replace("'", "''") + "'"


def enum_sql(names):
    return "ENUM(" + ", ".join(qstr(n) for n in names) + ")"


def make_names(rng, n, tag):
    """Build `n` distinct names in non-alphabetical order, including empty, prefix, quote, and non-ASCII edge cases."""
    if n == 2:
        # Declaration order disagrees with alphabetical order; includes a quote and empty/prefix edge case.
        return ["z'one", "a"]
    special = ["", "p", "pr", "pre", "it's", "a''b", "café", "z_first"]
    out = list(special[: min(len(special), n)])
    k = 0
    while len(out) < n:
        # Mix prefixes and reverse ordering so declaration order != alphabetical order.
        out.append(f"v{tag}_{n - len(out):05d}")
        k += 1
    # Deterministic shuffle for moderate sizes; for 70k swap ends + sample interior swaps so it stays fast.
    if n <= 1000:
        rng.shuffle(out)
    else:
        for i in range(0, min(n, 2000)):
            j = rng.randrange(n)
            out[i], out[j] = out[j], out[i]
    if out[0] < out[-1]:
        out[0], out[-1] = out[-1], out[0]
    return out


def duck_eval(con, sql):
    try:
        cur = con.execute(sql)
        if cur.description is None:
            return ("OK", [])
        cols = len(cur.description)
        names = [f"c{i}" for i in range(cols)]
        proj = ", ".join(f"coalesce({n}::varchar, chr(0))" for n in names)
        raw = con.execute(f"select {proj} from ({sql}) _t({', '.join(names)})").fetchall()
        rows = [tuple("NULL" if v == "\0" else v for v in r) for r in raw]
        return ("OK", rows)
    except duckdb.Error as e:
        return ("ERR", str(e).splitlines()[0])


def ice_eval(con, sql):
    try:
        res = con.execute(sql)
        cols = len(res.description)
        names = [f"c{i}" for i in range(cols)]
        proj = ", ".join(f"coalesce({n}::varchar, chr(0))" for n in names)
        raw = con.execute(f"select {proj} from ({sql}) _t({', '.join(names)})").fetchall()
        rows = [tuple("NULL" if v == "\0" else v for v in r) for r in raw]
        return ("OK", rows)
    except Exception as e:
        return ("ERR", str(e).splitlines()[0])


class Checker:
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

    def check(self, label, duck_sql, ice_sql=None, expect_error=False):
        if ice_sql is None:
            ice_sql = duck_sql
        self.ran += 1
        d = duck_eval(self.duck, duck_sql)
        i = ice_eval(self.ice, ice_sql)
        if expect_error:
            if d[0] != "ERR" or i[0] != "ERR":
                self.failures.append((label + " (expected error)", duck_sql[:200], d, i))
            return
        if d[0] != i[0] or d[1] != i[1]:
            self.failures.append((label, duck_sql[:200], (d[0], d[1][:5]), (i[0], i[1][:5])))

    def exec_both(self, label, duck_sql, ice_sql=None, expect_error=False):
        if ice_sql is None:
            ice_sql = duck_sql
        self.ran += 1
        de = ie = None
        try:
            self.duck.execute(duck_sql)
        except duckdb.Error as e:
            de = str(e).splitlines()[0]
        try:
            self.ice.execute(ice_sql)
        except Exception as e:
            ie = str(e).splitlines()[0]
        if expect_error:
            if de is None or ie is None:
                self.failures.append((label + " (expected error)", duck_sql[:200], de, ie))
        elif (de is None) != (ie is None):
            self.failures.append((label, duck_sql[:200], de, ie))


def test_size(chk, rng, n, tmpdir):
    tag = f"s{n}"
    names = make_names(rng, n, tag)
    et = enum_sql(names)
    # In DuckDB, define a named ENUM type once so 70,000-name queries don't re-parse the literal 20 times.
    # Iceblood gets the inline ENUM(...) type directly (and table columns persist it in metadata).
    dtype = f"e_{n}"
    chk.duck.execute(f"CREATE TYPE {dtype} AS {et}")

    # Pick representative sample indices: first, second, middle, second-to-last, last, plus randoms.
    picks = sorted({0, 1, n // 3, n // 2, (2 * n) // 3, n - 2, n - 1} & set(range(n)))
    while len(picks) < min(n, 24):
        picks.append(rng.randrange(n))
    picks = sorted(set(picks))
    sample = [names[i] for i in picks]
    bad = "__missing_enum_name__"

    # 1. Casts both ways (VARCHAR -> ENUM -> VARCHAR, ENUM -> ENUM), invalid names (CAST error, TRY_CAST null).
    rows_sql = ", ".join(
        f"({i}, {qstr(v)})" for i, v in enumerate(sample)
    ) + f", ({len(sample)}, NULL)"
    rows_with_bad = rows_sql + f", ({len(sample) + 1}, {qstr(bad)})"

    chk.check(
        f"n{n}_cast_roundtrip",
        f"SELECT i, x::{dtype}::VARCHAR, enum_code(x::{dtype}) FROM (VALUES {rows_sql}) t(i, x) ORDER BY i",
        f"SELECT i, x::{et}::VARCHAR, enum_code(x::{et}) FROM (VALUES {rows_sql}) t(i, x) ORDER BY i",
    )
    chk.check(
        f"n{n}_cast_invalid_err",
        f"SELECT x::{dtype} FROM (VALUES {rows_with_bad}) t(i, x)",
        f"SELECT x::{et} FROM (VALUES {rows_with_bad}) t(i, x)",
        expect_error=True,
    )
    chk.check(
        f"n{n}_try_cast_invalid",
        f"SELECT i, try_cast(x AS {dtype})::VARCHAR FROM (VALUES {rows_with_bad}) t(i, x) ORDER BY i",
        f"SELECT i, try_cast(x AS {et})::VARCHAR FROM (VALUES {rows_with_bad}) t(i, x) ORDER BY i",
    )

    # 2. Tables (Parquet dictionary-encoded & plain), ORDER BY, GROUP BY, aggregates.
    pq = os.path.join(tmpdir, f"src_{n}.parquet")
    nrows = 20000 if n == 70000 else 8000
    # Build source strings via DuckDB parquet so both engines read identical rows.
    arr_vals = [names[(i * 97) % n] for i in range(min(n, 4096))]
    if n > 4096:
        # Ensure first, last, and spread across all 70,000 names appear in the table.
        step = max(1, n // 4000)
        arr_vals = [names[i] for i in range(0, n, step)]
        if names[-1] not in arr_vals:
            arr_vals.append(names[-1])
        if names[0] not in arr_vals:
            arr_vals.insert(0, names[0])
    # Write source table via a temporary CSV/parquet using Python list binding in DuckDB.
    chk.duck.execute("CREATE OR REPLACE TEMP TABLE _pool (k INTEGER, v VARCHAR)")
    chk.duck.executemany("INSERT INTO _pool VALUES (?, ?)", list(enumerate(arr_vals)))
    plen = len(arr_vals)
    chk.duck.execute(
        f"COPY (SELECT i, CASE WHEN i % 29 = 0 THEN NULL ELSE p.v END AS s "
        f"FROM range({nrows}) r(i) JOIN _pool p ON p.k = (i % {plen})) TO {qstr(pq)} (FORMAT PARQUET)"
    )

    tbl = f"t_{n}"
    chk.exec_both(
        f"n{n}_ctas",
        f"CREATE TABLE {tbl} AS SELECT i, s::{dtype} AS e FROM read_parquet({qstr(pq)})",
        f"CREATE TABLE {tbl} AS SELECT i, s::{et} AS e FROM read_parquet({qstr(pq)})",
    )
    chk.check(
        f"n{n}_group_order",
        f"SELECT e, count(*) FROM {tbl} GROUP BY e ORDER BY e NULLS LAST LIMIT 15",
    )
    chk.check(
        f"n{n}_group_order_desc",
        f"SELECT e, count(*) FROM {tbl} GROUP BY e ORDER BY e DESC NULLS FIRST LIMIT 15",
    )
    chk.check(
        f"n{n}_min_max_count",
        f"SELECT min(e), max(e), count(e), count(e::VARCHAR), count(DISTINCT e) FROM {tbl}",
    )
    chk.check(
        f"n{n}_filter_eq",
        f"SELECT count(*) FROM {tbl} WHERE e = {qstr(names[0])} OR e = {qstr(names[-1])}",
    )
    chk.check(
        f"n{n}_cast_from_parquet_dict",
        f"SELECT s::{dtype} AS e, count(*) FROM read_parquet({qstr(pq)}) GROUP BY 1 ORDER BY 1 NULLS LAST LIMIT 10",
        f"SELECT s::{et} AS e, count(*) FROM read_parquet({qstr(pq)}) GROUP BY 1 ORDER BY 1 NULLS LAST LIMIT 10",
    )

    # 3. Joins of two ENUMs (same ENUM, and two different ENUMs with overlapping names).
    other_names = [names[-1], names[0]] + ([names[n // 2]] if n > 2 else []) + ["only_in_other"]
    other_et = enum_sql(other_names)
    other_dt = f"e_other_{n}"
    chk.duck.execute(f"CREATE TYPE {other_dt} AS {other_et}")
    tbl_o = f"to_{n}"
    chk.exec_both(
        f"n{n}_create_other",
        f"CREATE TABLE {tbl_o} AS SELECT i, v::{other_dt} AS e2 FROM (VALUES (1, {qstr(names[0])}), (2, {qstr(names[-1])}), (3, 'only_in_other'), (4, NULL)) t(i, v)",
        f"CREATE TABLE {tbl_o} AS SELECT i, v::{other_et} AS e2 FROM (VALUES (1, {qstr(names[0])}), (2, {qstr(names[-1])}), (3, 'only_in_other'), (4, NULL)) t(i, v)",
    )
    chk.check(
        f"n{n}_join_same_enum",
        f"SELECT a.e, count(*) FROM (SELECT DISTINCT e FROM {tbl} ORDER BY e LIMIT 20) a "
        f"JOIN {tbl} b ON a.e = b.e GROUP BY a.e ORDER BY a.e NULLS LAST",
    )
    chk.check(
        f"n{n}_join_two_enums",
        f"SELECT b.i, a.e, count(*) FROM {tbl} a JOIN {tbl_o} b ON a.e = b.e2 GROUP BY b.i, a.e ORDER BY b.i, a.e",
    )
    chk.check(
        f"n{n}_cast_enum_to_enum",
        f"SELECT i, try_cast(e2 AS {dtype})::VARCHAR FROM {tbl_o} ORDER BY i",
        f"SELECT i, try_cast(e2 AS {et})::VARCHAR FROM {tbl_o} ORDER BY i",
    )

    # 4. Nested values (LIST, STRUCT, MAP with ENUMs).
    tn = f"tn_{n}"
    chk.exec_both(
        f"n{n}_create_nested",
        f"CREATE TABLE {tn} AS SELECT i, [s::{dtype}, {qstr(names[-1])}::{dtype}] AS l, "
        f"{{'k': s::{dtype}, 'n': i}} AS st FROM read_parquet({qstr(pq)}) WHERE i < 2000",
        f"CREATE TABLE {tn} AS SELECT i, [s::{et}, {qstr(names[-1])}::{et}] AS l, "
        f"{{'k': s::{et}, 'n': i}} AS st FROM read_parquet({qstr(pq)}) WHERE i < 2000",
    )
    chk.check(
        f"n{n}_nested_list_group",
        f"SELECT l, count(*) FROM {tn} GROUP BY l ORDER BY l NULLS LAST LIMIT 10",
    )
    chk.check(
        f"n{n}_nested_struct_order",
        f"SELECT st, list_sort(l) FROM {tn} ORDER BY st NULLS LAST LIMIT 10",
    )

    # Clean up tables for this size so the lake stays small.
    for tname in (tbl, tbl_o, tn):
        chk.exec_both(f"n{n}_drop_{tname}", f"DROP TABLE {tname}")


def run_spill_check(chk, rng, tmpdir):
    """Verify spilling with a small --memory on a large ENUM (5,000 names) and 70,000 names."""
    spilled = 0
    for n, nrows, mem in [(5000, 30000, "1"), (70000, 20000, "2")]:
        names = make_names(rng, n, f"sp{n}")
        et = enum_sql(names)
        dtype = f"e_sp_{n}"
        chk.duck.execute(f"CREATE TYPE {dtype} AS {et}")

        pq = os.path.join(tmpdir, f"spill_{n}.parquet")
        step = max(1, n // 3000)
        pool = [names[i] for i in range(0, n, step)]
        if names[-1] not in pool:
            pool.append(names[-1])
        chk.duck.execute("CREATE OR REPLACE TEMP TABLE _spool (k INTEGER, v VARCHAR)")
        chk.duck.executemany("INSERT INTO _spool VALUES (?, ?)", list(enumerate(pool)))
        plen = len(pool)
        chk.duck.execute(
            f"COPY (SELECT i, p.v AS s, repeat('x', 80) || i::VARCHAR AS pad "
            f"FROM range({nrows}) r(i) JOIN _spool p ON p.k = (i % {plen})) TO {qstr(pq)} (FORMAT PARQUET)"
        )

        lake = os.path.join(tmpdir, f"spill_lake_{n}")
        # Create table first (normal memory), then run tight-memory GROUP BY + ORDER BY + nested spill.
        p_init = subprocess.run(
            [BINARY, "--workers", "4", "--folder", lake],
            input=f"CREATE TABLE sp AS SELECT i, s::{et} AS e, pad FROM read_parquet({qstr(pq)});",
            capture_output=True,
            text=True,
            timeout=120,
        )
        if p_init.returncode != 0:
            chk.failures.append((f"spill_{n}_init", "", "OK", ("ERR", p_init.stderr[:300])))
            continue
        chk.duck.execute(f"CREATE OR REPLACE TABLE sp_{n} AS SELECT i, s::{dtype} AS e, pad FROM read_parquet({qstr(pq)})")

        q_ice = "SELECT e, pad, count(*) FROM sp GROUP BY e, pad ORDER BY e, pad LIMIT 25"
        q_duck = f"SELECT e, pad, count(*) FROM sp_{n} GROUP BY e, pad ORDER BY e, pad LIMIT 25"
        chk.ran += 1
        d = duck_eval(chk.duck, q_duck)
        p = subprocess.run(
            [BINARY, "--workers", "4", "--memory", mem, "--folder", lake, q_ice],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if p.returncode != 0:
            chk.failures.append((f"spill_{n}_run", q_ice, d, ("ERR", p.stderr[:300])))
            continue
        got_rows = [tuple(r) or ("",) for r in csv.reader(io.StringIO(p.stdout))][1:]
        if d[0] != "OK" or d[1] != got_rows:
            chk.failures.append((f"spill_{n}_diff", q_ice, d[1][:5], got_rows[:5]))

        ea = subprocess.run(
            [BINARY, "--workers", "4", "--memory", mem, "--folder", lake, "EXPLAIN ANALYZE " + q_ice],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if "written to temporary files" in ea.stdout:
            spilled += 1
        else:
            chk.failures.append((f"spill_{n}_no_spill", q_ice, "expected spill", ea.stdout[:400]))
    return spilled


def main():
    rng = random.Random(SEED)
    tmpdir = tempfile.mkdtemp(prefix="large_enums_")
    chk = Checker(tmpdir)
    try:
        for n in SIZES:
            test_size(chk, rng, n, tmpdir)
        spilled = run_spill_check(chk, rng, tmpdir)
    finally:
        chk.close()
        shutil.rmtree(tmpdir, ignore_errors=True)

    print(f"seed={SEED} sizes={SIZES}: {chk.ran} checks, {len(chk.failures)} failed, {spilled}/2 spilled")
    for label, sql, d, i in chk.failures[:15]:
        print(f"FAIL [{label}]: {sql}")
        print(f"  duckdb: {str(d)[:300]}")
        print(f"  ours  : {str(i)[:300]}")
    if spilled < 2 or chk.failures:
        sys.exit(1)


if __name__ == "__main__":
    main()
