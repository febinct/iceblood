"""Differential and integration tests for DO blocks (issue #1745).

Usage:
  python3 tests/syntax/do_blocks.py ICEBLOOD [SEED [ROUNDS]] [--memory]

Covers:
  1. Literal examples from issue #1745.
  2. Randomized PL/pgSQL programs compared against a Python reference interpreter
     sending each SQL statement singly to a separate equal lake (tables, notices, errors).
  3. Statement splitters (CLI, PG simple query, dbt script.py) with nested dollar tags, `;`, `$1`, `'`, `--`.
  4. Cancellation & time limits over HTTP and PostgreSQL (including WHEN OTHERS not catching them).
  5. Live PostgreSQL comparison (when `postgres` + `initdb` + `psycopg` are available in the environment).
  6. Optional 5M-row FOR loop under `--memory 200MB` (`--memory`).
"""

import concurrent.futures
import csv
import glob
import io
import json
import os
import pathlib
import random
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_cli(binary, folder, sql, extra_args=(), timeout=60):
    cmd = [binary, "--no-init", "--folder", folder, *extra_args, sql]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def cli_rows(binary, folder, sql):
    p = run_cli(binary, folder, sql)
    if p.returncode != 0:
        raise RuntimeError(f"query failed ({sql}): {p.stderr.strip()}")
    rows = list(csv.reader(io.StringIO(p.stdout)))
    return rows[1:] if rows else []


def extract_notices(stderr):
    out = []
    for line in stderr.splitlines():
        for sev in ("DEBUG: ", "LOG: ", "INFO: ", "NOTICE: ", "WARNING: "):
            if line.startswith(sev):
                out.append(line)
                break
    return out


# ---- 1. Literal issue #1745 examples ----

def test_issue_1745_examples(binary):
    with tempfile.TemporaryDirectory(prefix="iceblood-do-1745-") as d:
        setup = """
            CREATE TABLE a (i INT);
            CREATE TABLE b (i INT);
            CREATE TABLE todo (name VARCHAR);
            CREATE TABLE "select" (i INT);
            INSERT INTO todo VALUES ('a'), ('select');
        """
        r = run_cli(binary, d, setup)
        assert r.returncode == 0, r.stderr

        # Example 1: conditional insert
        ex1 = """
            DO $$ BEGIN
                IF (SELECT count(*) FROM a) = 0 THEN INSERT INTO a VALUES (1); END IF;
            END $$
        """
        r = run_cli(binary, d, ex1)
        assert r.returncode == 0, r.stderr
        assert cli_rows(binary, d, "SELECT i FROM a ORDER BY i") == [["1"]]

        # Running Example 1 a second time does nothing (count != 0)
        r = run_cli(binary, d, ex1)
        assert r.returncode == 0, r.stderr
        assert cli_rows(binary, d, "SELECT count(*) FROM a") == [["1"]]

        # Example 2: loop over a list of tables, with dynamic SQL
        ex2 = """
            DO $$
            DECLARE t TEXT;
            BEGIN
                FOR t IN SELECT name FROM todo LOOP
                    EXECUTE format('INSERT INTO %I VALUES (1)', t);
                END LOOP;
            END $$;
        """
        r = run_cli(binary, d, ex2)
        assert r.returncode == 0, r.stderr
        assert cli_rows(binary, d, "SELECT count(*) FROM a") == [["2"]]
        assert cli_rows(binary, d, 'SELECT count(*) FROM "select"') == [["1"]]

        # Example 3: carry on after an error
        ex3 = """
            DO $$ BEGIN
                INSERT INTO a VALUES (CAST('x' AS INT));
            EXCEPTION WHEN OTHERS THEN
                INSERT INTO b VALUES (-1);
            END $$;
        """
        r = run_cli(binary, d, ex3)
        assert r.returncode == 0, r.stderr
        assert cli_rows(binary, d, "SELECT i FROM b") == [["-1"]]


# ---- 2. Randomized PL/pgSQL AST + Reference Interpreter ----

PG_RESERVED = set(
    "all analyse analyze and any array as asc asymmetric authorization binary both case cast check "
    "collate collation column concurrently constraint create cross current_catalog current_date "
    "current_role current_schema current_time current_timestamp current_user default deferrable desc "
    "distinct do else end except false fetch for foreign freeze from full grant group having ilike "
    "in initially inner intersect into is isnull join lateral leading left like limit localtime "
    "localtimestamp natural not notnull null offset on only or order outer overlaps placing primary "
    "references returning right select session_user similar some symmetric system_user table "
    "tablesample then to trailing true union unique user using variadic verbose when where window with".split()
)


def pg_quote_ident(s):
    if not s or not (s[0].islower() and s[0].isascii() or s[0] == "_"):
        return '"' + s.replace('"', '""') + '"'
    if any(not ((c.islower() and c.isascii()) or c.isdigit() or c == "_") for c in s):
        return '"' + s.replace('"', '""') + '"'
    if s in PG_RESERVED:
        return '"' + s + '"'
    return s


def pg_quote_literal(s):
    if s is None:
        return None
    txt = str(s)
    if "\\" in txt:
        return "E'" + txt.replace("\\", "\\\\").replace("'", "''") + "'"
    return "'" + txt.replace("'", "''") + "'"


def pg_quote_nullable(s):
    return "NULL" if s is None else pg_quote_literal(s)


def sql_lit(val, typ="INT"):
    if val is None:
        return f"CAST(NULL AS {typ})"
    if typ == "BOOLEAN":
        return "true" if val else "false"
    if typ in ("INT", "BIGINT"):
        return str(int(val))
    if typ.startswith("DECIMAL"):
        return f"CAST({val} AS {typ})"
    if typ == "VARCHAR":
        return pg_quote_literal(val)
    return pg_quote_literal(str(val))


class PlReturn(Exception):
    pass


class PlExit(Exception):
    def __init__(self, label=""):
        self.label = label


class PlContinue(Exception):
    def __init__(self, label=""):
        self.label = label


class PlRaised(Exception):
    def __init__(self, msg):
        super().__init__(msg)
        self.msg = msg


class RefInterpreter:
    """Reference interpreter for our random PL/pgSQL subset, sending each SQL statement singly."""

    def __init__(self, binary, folder):
        self.binary = binary
        self.folder = folder
        self.frames = [{"_label": "", "found": False}]
        self.row_count = 0
        self.notices = []
        self.active_err = None

    def get_var(self, name):
        low = name.lower()
        for f in reversed(self.frames):
            if low in f:
                return f[low]
        raise RuntimeError(f"unknown var {name}")

    def set_var(self, name, val):
        low = name.lower()
        for f in reversed(self.frames):
            if low in f:
                f[low] = val
                return
        raise RuntimeError(f"unknown var {name}")

    def set_found(self, val):
        self.frames[0]["found"] = bool(val)

    def run_sql_one(self, sql):
        r = run_cli(self.binary, self.folder, sql)
        if r.returncode != 0:
            raise PlRaised(r.stderr.strip())
        rows = list(csv.reader(io.StringIO(r.stdout)))
        return rows[1:] if rows else []

    def exec_block(self, blk):
        frame = {"_label": blk.get("label", "")}
        self.frames.append(frame)
        try:
            for d in blk["decls"]:
                frame[d["name"].lower()] = d["init"]
            if blk.get("handler") is None:
                self.exec_stmts(blk["body"])
            else:
                try:
                    self.exec_stmts(blk["body"])
                except (PlReturn, PlExit, PlContinue):
                    raise
                except PlRaised as e:
                    prev = self.active_err
                    self.active_err = e
                    self.frames.append({"_label": "", "sqlerrm": e.msg})
                    try:
                        self.exec_stmts(blk["handler"])
                    finally:
                        self.frames.pop()
                        self.active_err = prev
        except PlExit as ex:
            if ex.label and blk.get("label") and ex.label.lower() == blk["label"].lower():
                return
            raise
        finally:
            self.frames.pop()

    def exec_stmts(self, stmts):
        for s in stmts:
            self.exec_stmt(s)

    def exec_stmt(self, s):
        k = s["kind"]
        if k == "null":
            return
        if k == "return":
            raise PlReturn()
        if k == "block":
            self.exec_block(s["block"])
        elif k == "assign_add":
            cur = self.get_var(s["var"])
            self.set_var(s["var"], (cur or 0) + s["delta"])
        elif k == "assign_lit":
            self.set_var(s["var"], s["val"])
        elif k == "insert_var":
            v = self.get_var(s["var"])
            tag = s["tag"]
            tbl = pg_quote_ident(s["table"])
            self.run_sql_one(f"INSERT INTO {tbl} VALUES ({sql_lit(v, 'INT')}, {pg_quote_literal(tag)})")
            self.row_count = 1
            self.set_found(True)
        elif k == "exec_fmt_insert":
            tbl = pg_quote_ident(s["table"])
            v = self.get_var(s["var"])
            tag = s["tag"]
            if s["use_using"]:
                self.run_sql_one(f"INSERT INTO {tbl} VALUES ({sql_lit(v, 'INT')}, {pg_quote_literal(tag)})")
            else:
                self.run_sql_one(f"INSERT INTO {tbl} VALUES ({sql_lit(v, 'INT')}, {pg_quote_nullable(tag)})")
            self.row_count = 1
            self.set_found(True)
        elif k == "if":
            rows = self.run_sql_one(f"SELECT count(*) FROM {pg_quote_ident(s['table'])}")
            cnt = int(rows[0][0])
            if cnt == s["cmp"]:
                self.exec_stmts(s["then"])
            elif cnt > s["cmp"] and s.get("elsif") is not None:
                self.exec_stmts(s["elsif"])
            else:
                self.exec_stmts(s["else"])
        elif k == "for_int":
            lo, hi, by, rev = s["lo"], s["hi"], s["by"], s["reverse"]
            vals = list(range(lo, hi - 1, -by)) if rev else list(range(lo, hi + 1, by))
            iterated = False
            self.frames.append({"_label": s.get("label", ""), s["var"].lower(): lo})
            try:
                for v in vals:
                    iterated = True
                    self.frames[-1][s["var"].lower()] = v
                    try:
                        self.exec_stmts(s["body"])
                    except PlContinue as c:
                        if not c.label or c.label.lower() == s.get("label", "").lower():
                            continue
                        raise
                    except PlExit as ex:
                        if not ex.label or ex.label.lower() == s.get("label", "").lower():
                            break
                        raise
            finally:
                self.frames.pop()
                self.set_found(iterated)
        elif k == "while":
            lbl = s.get("label", "")
            while (self.get_var(s["var"]) or 0) < s["limit"]:
                try:
                    self.exec_stmts(s["body"])
                except PlContinue as c:
                    if not c.label or c.label.lower() == lbl.lower():
                        continue
                    raise
                except PlExit as ex:
                    if not ex.label or ex.label.lower() == lbl.lower():
                        break
                    raise
        elif k == "for_query":
            tbl = pg_quote_ident(s["table"])
            rows = self.run_sql_one(f"SELECT id, tag FROM {tbl} ORDER BY id, tag")
            iterated = False
            lbl = s.get("label", "")
            self.frames.append({"_label": lbl, "r_id": None, "r_tag": None})
            try:
                for row in rows:
                    iterated = True
                    self.frames[-1]["r_id"] = int(row[0]) if row[0] != "NULL" else None
                    self.frames[-1]["r_tag"] = None if row[1] == "NULL" else row[1]
                    try:
                        self.exec_stmts(s["body"])
                    except PlContinue as c:
                        if not c.label or c.label.lower() == lbl.lower():
                            continue
                        raise
                    except PlExit as ex:
                        if not ex.label or ex.label.lower() == lbl.lower():
                            break
                        raise
            finally:
                self.frames.pop()
                self.set_found(iterated)
        elif k == "insert_rec":
            tbl = pg_quote_ident(s["table"])
            rid = self.get_var("r_id")
            rtag = self.get_var("r_tag")
            self.run_sql_one(f"INSERT INTO {tbl} VALUES ({sql_lit(rid, 'INT')}, {pg_quote_nullable(rtag)})")
            self.row_count = 1
            self.set_found(True)
        elif k == "select_into":
            tbl = pg_quote_ident(s["table"])
            rows = self.run_sql_one(f"SELECT id FROM {tbl} WHERE id = {s['match_id']} ORDER BY id")
            if len(rows) == 0:
                self.row_count = 0
                self.set_found(False)
                if s["strict"]:
                    raise PlRaised("query returned no rows")
                self.set_var(s["var"], None)
            elif len(rows) > 1 and s["strict"]:
                raise PlRaised("query returned more than one row")
            else:
                self.set_var(s["var"], int(rows[0][0]) if rows[0][0] != "NULL" else None)
                self.row_count = 1
                self.set_found(True)
        elif k == "perform_diag":
            tbl = pg_quote_ident(s["table"])
            rows = self.run_sql_one(f"SELECT id FROM {tbl}")
            self.row_count = len(rows)
            self.set_found(len(rows) > 0)
            self.set_var(s["var"], self.row_count)
        elif k == "exit_when":
            if (self.get_var(s["var"]) or 0) >= s["threshold"]:
                raise PlExit(s.get("label", ""))
        elif k == "continue_when":
            if (self.get_var(s["var"]) or 0) == s["val"]:
                raise PlContinue(s.get("label", ""))
        elif k == "raise_notice":
            v = self.get_var(s["var"])
            disp = "<NULL>" if v is None else str(v)
            self.notices.append(f"{s['level']}: {s['prefix']}{disp}")
        elif k == "raise_exc":
            raise PlRaised(s["msg"])
        elif k == "rethrow":
            raise self.active_err
        elif k == "bad_cast":
            self.run_sql_one("SELECT CAST('not_a_number' AS INT)")


def render_block(blk, outer=True):
    lines = []
    if blk.get("label"):
        lines.append(f"<<{blk['label']}>>")
    if blk["decls"]:
        lines.append("DECLARE")
        for d in blk["decls"]:
            init_s = sql_lit(d["init"], d["typ"])
            lines.append(f"  {d['name']} {d['typ']} := {init_s};")
    lines.append("BEGIN")
    for s in blk["body"]:
        lines.append(render_stmt(s))
    if blk.get("handler") is not None:
        lines.append("EXCEPTION WHEN OTHERS THEN")
        for s in blk["handler"]:
            lines.append(render_stmt(s))
    end_lbl = f" {blk['label']}" if blk.get("label") else ""
    lines.append(f"END{end_lbl}{'' if outer else ';'}")
    return "\n".join(lines)


def render_stmt(s):
    k = s["kind"]
    if k == "null":
        return "NULL;"
    if k == "return":
        return "RETURN;"
    if k == "block":
        return render_block(s["block"], outer=False)
    if k == "assign_add":
        op = ":=" if s.get("colon", True) else "="
        return f"{s['var']} {op} COALESCE({s['var']}, 0) + {s['delta']};"
    if k == "assign_lit":
        return f"{s['var']} := {sql_lit(s['val'], 'INT')};"
    if k == "insert_var":
        tbl = pg_quote_ident(s["table"])
        return f"INSERT INTO {tbl} VALUES ({s['var']}, {pg_quote_literal(s['tag'])});"
    if k == "exec_fmt_insert":
        if s["use_using"]:
            return f"EXECUTE format('INSERT INTO %I VALUES ($1, $2)', {pg_quote_literal(s['table'])}) USING {s['var']}, {pg_quote_literal(s['tag'])};"
        return f"EXECUTE format('INSERT INTO %I VALUES (%s, %L)', {pg_quote_literal(s['table'])}, COALESCE(CAST({s['var']} AS VARCHAR), 'NULL'), {pg_quote_literal(s['tag'])});"
    if k == "if":
        tbl = pg_quote_ident(s["table"])
        parts = [f"IF (SELECT count(*) FROM {tbl}) = {s['cmp']} THEN"]
        parts += [render_stmt(x) for x in s["then"]]
        if s.get("elsif") is not None:
            kw = "ELSIF" if s.get("use_elsif", True) else "ELSEIF"
            parts.append(f"{kw} (SELECT count(*) FROM {tbl}) > {s['cmp']} THEN")
            parts += [render_stmt(x) for x in s["elsif"]]
        parts.append("ELSE")
        parts += [render_stmt(x) for x in s["else"]]
        parts.append("END IF;")
        return "\n".join(parts)
    if k == "for_int":
        lbl = s.get("label", "")
        pre = f"<<{lbl}>> " if lbl else ""
        rev = "REVERSE " if s["reverse"] else ""
        by = f" BY {s['by']}" if s["by"] != 1 else ""
        body = "\n".join(render_stmt(x) for x in s["body"])
        end_lbl = f" {lbl}" if lbl else ""
        return f"{pre}FOR {s['var']} IN {rev}{s['lo']}..{s['hi']}{by} LOOP\n{body}\nEND LOOP{end_lbl};"
    if k == "while":
        lbl = s.get("label", "")
        pre = f"<<{lbl}>> " if lbl else ""
        body = "\n".join(render_stmt(x) for x in s["body"])
        end_lbl = f" {lbl}" if lbl else ""
        return f"{pre}WHILE COALESCE({s['var']}, 0) < {s['limit']} LOOP\n{body}\nEND LOOP{end_lbl};"
    if k == "for_query":
        lbl = s.get("label", "")
        pre = f"<<{lbl}>> " if lbl else ""
        tbl = pg_quote_ident(s["table"])
        body = "\n".join(render_stmt(x) for x in s["body"])
        end_lbl = f" {lbl}" if lbl else ""
        if s.get("dynamic"):
            q_str = pg_quote_literal(f"SELECT id, tag FROM {tbl} ORDER BY id, tag")
            return f"{pre}FOR r IN EXECUTE {q_str} LOOP\n{body}\nEND LOOP{end_lbl};"
        return f"{pre}FOR r IN SELECT id, tag FROM {tbl} ORDER BY id, tag LOOP\n{body}\nEND LOOP{end_lbl};"
    if k == "insert_rec":
        tbl = pg_quote_ident(s["table"])
        return f"INSERT INTO {tbl} VALUES (r.id, r.tag);"
    if k == "select_into":
        tbl = pg_quote_ident(s["table"])
        st = "STRICT " if s["strict"] else ""
        return f"SELECT id INTO {st}{s['var']} FROM {tbl} WHERE id = {s['match_id']} ORDER BY id;"
    if k == "perform_diag":
        tbl = pg_quote_ident(s["table"])
        return f"PERFORM id FROM {tbl};\nGET DIAGNOSTICS {s['var']} = ROW_COUNT;"
    if k == "exit_when":
        lbl = f" {s['label']}" if s.get("label") else ""
        return f"EXIT{lbl} WHEN COALESCE({s['var']}, 0) >= {s['threshold']};"
    if k == "continue_when":
        lbl = f" {s['label']}" if s.get("label") else ""
        return f"CONTINUE{lbl} WHEN COALESCE({s['var']}, 0) = {s['val']};"
    if k == "raise_notice":
        return f"RAISE {s['level']} {pg_quote_literal(s['prefix'] + '%')}, {s['var']};"
    if k == "raise_exc":
        return f"RAISE EXCEPTION {pg_quote_literal(s['msg'])};"
    if k == "rethrow":
        return "RAISE;"
    if k == "bad_cast":
        return "PERFORM CAST('not_a_number' AS INT);"
    raise RuntimeError(f"unknown stmt kind {k}")


def gen_random_program(rng, round_idx):
    tables = ["t0", "t1", "select"]
    body = []
    # Mix of IF, FOR int, WHILE, FOR query (including snapshot self-insert!), nested block + shadowing + EXCEPTION, EXECUTE format, SELECT INTO, PERFORM + GET DIAGNOSTICS, RAISE NOTICE.
    for step in range(rng.randint(3, 6)):
        choice = rng.choice(["if", "for_int", "while", "for_query", "nested_exc", "select_into", "perform_diag", "exec_fmt"])
        if choice == "if":
            t = rng.choice(tables)
            body.append({
                "kind": "if",
                "table": t,
                "cmp": rng.randint(0, 3),
                "use_elsif": rng.choice([True, False]),
                "then": [{"kind": "assign_add", "var": "x", "delta": rng.randint(1, 5)}, {"kind": "insert_var", "table": "t0", "var": "x", "tag": f"if_then_{step}"}],
                "elsif": [{"kind": "insert_var", "table": "t1", "var": "x", "tag": f"if_el_{step}"}],
                "else": [{"kind": "raise_notice", "level": "NOTICE", "prefix": f"el{step}=", "var": "x"}],
            })
        elif choice == "for_int":
            rev = rng.choice([True, False])
            lo, hi = (rng.randint(4, 6), rng.randint(1, 2)) if rev else (rng.randint(1, 2), rng.randint(4, 6))
            by = rng.choice([1, 2])
            lbl = f"lp_{step}"
            lbody = [
                {"kind": "continue_when", "var": "i", "val": 3, "label": lbl if rng.random() < 0.5 else ""},
                {"kind": "assign_add", "var": "x", "delta": 1, "colon": rng.choice([True, False])},
                {"kind": "insert_var", "table": rng.choice(tables), "var": "i", "tag": f"fi_{step}"},
                {"kind": "exit_when", "var": "x", "threshold": 25, "label": lbl if rng.random() < 0.5 else ""},
            ]
            body.append({"kind": "for_int", "label": lbl, "var": "i", "lo": lo, "hi": hi, "by": by, "reverse": rev, "body": lbody})
        elif choice == "while":
            body.append({"kind": "assign_lit", "var": "w", "val": 0})
            body.append({
                "kind": "while",
                "label": f"wl_{step}",
                "var": "w",
                "limit": rng.randint(2, 4),
                "body": [
                    {"kind": "assign_add", "var": "w", "delta": 1},
                    {"kind": "insert_var", "table": "t1", "var": "w", "tag": f"wh_{step}"},
                ],
            })
        elif choice == "for_query":
            src = rng.choice(["t0", "t1"])
            # Reading and inserting into the SAME table tests snapshot-as-of-start!
            dst = src if rng.random() < 0.5 else rng.choice(tables)
            body.append({
                "kind": "for_query",
                "label": f"fq_{step}",
                "table": src,
                "dynamic": rng.choice([True, False]),
                "body": [{"kind": "insert_rec", "table": dst}],
            })
        elif choice == "nested_exc":
            fail_kind = rng.choice(["bad_cast", "raise_exc", "strict_empty", "ok"])
            inner_body = [{"kind": "assign_add", "var": "x", "delta": 10}, {"kind": "insert_var", "table": "t0", "var": "x", "tag": f"pre_{step}"}]
            if fail_kind == "bad_cast":
                inner_body.append({"kind": "bad_cast"})
            elif fail_kind == "raise_exc":
                inner_body.append({"kind": "raise_exc", "msg": f"boom_{step}"})
            elif fail_kind == "strict_empty":
                inner_body.append({"kind": "select_into", "table": "t0", "match_id": 99999, "var": "x", "strict": True})
            inner_body.append({"kind": "insert_var", "table": "t1", "var": "x", "tag": f"post_{step}"})
            handler = [
                {"kind": "insert_var", "table": "t1", "var": "x", "tag": f"caught_{step}"},
                {"kind": "raise_notice", "level": "WARNING", "prefix": f"h{step}=", "var": "x"},
            ]
            body.append({
                "kind": "block",
                "block": {
                    "label": f"nb_{step}",
                    "decls": [{"name": "x", "typ": "INT", "init": rng.randint(100, 120)}],
                    "body": inner_body,
                    "handler": handler,
                },
            })
        elif choice == "select_into":
            body.append({"kind": "select_into", "table": "t0", "match_id": rng.choice([1, 9999]), "var": "y", "strict": False})
            body.append({"kind": "raise_notice", "level": "NOTICE", "prefix": f"si{step}=", "var": "y"})
        elif choice == "perform_diag":
            body.append({"kind": "perform_diag", "table": rng.choice(tables), "var": "rc"})
            body.append({"kind": "insert_var", "table": "t1", "var": "rc", "tag": f"rc_{step}"})
        elif choice == "exec_fmt":
            body.append({
                "kind": "exec_fmt_insert",
                "table": rng.choice(tables),
                "var": "x",
                "tag": f"ef_{step}",
                "use_using": rng.choice([True, False]),
            })

    if rng.random() < 0.2:
        body.append({"kind": "return"})
        body.append({"kind": "insert_var", "table": "t0", "var": "x", "tag": "unreachable"})

    return {
        "label": f"root_{round_idx}",
        "decls": [
            {"name": "x", "typ": "INT", "init": rng.randint(1, 5)},
            {"name": "y", "typ": "INT", "init": 0},
            {"name": "w", "typ": "INT", "init": 0},
            {"name": "rc", "typ": "BIGINT", "init": 0},
        ],
        "body": body,
        "handler": None,
    }


def dump_tables(binary, folder):
    out = {}
    for tbl in ["t0", "t1", "select"]:
        out[tbl] = cli_rows(binary, folder, f"SELECT id, tag FROM {pg_quote_ident(tbl)} ORDER BY id NULLS LAST, tag NULLS LAST")
    return out


def test_random_differential(binary, seed, rounds):
    rng = random.Random(seed)
    for r in range(rounds):
        prog = gen_random_program(rng, r)
        tag = f"$r{r}$" if r % 2 == 1 else "$$"
        do_sql = f"DO {'LANGUAGE plpgsql ' if r % 3 == 0 else ''}{tag}\n{render_block(prog)}\n{tag};"
        init_sql = """
            CREATE TABLE t0 (id INT, tag VARCHAR);
            CREATE TABLE t1 (id INT, tag VARCHAR);
            CREATE TABLE "select" (id INT, tag VARCHAR);
            INSERT INTO t0 VALUES (1, 'seed0'), (2, 'seed1');
            INSERT INTO t1 VALUES (10, 'init');
        """
        with tempfile.TemporaryDirectory(prefix="iceblood-do-a-") as da, tempfile.TemporaryDirectory(prefix="iceblood-do-b-") as db:
            assert run_cli(binary, da, init_sql).returncode == 0
            assert run_cli(binary, db, init_sql).returncode == 0

            res_a = run_cli(binary, da, do_sql)
            notices_a = extract_notices(res_a.stderr)

            interp = RefInterpreter(binary, db)
            err_b = None
            try:
                interp.exec_block(prog)
            except PlReturn:
                pass
            except PlRaised as e:
                err_b = e.msg

            assert (res_a.returncode == 0) == (err_b is None), f"round {r} status mismatch: A=({res_a.returncode}, {res_a.stderr}) B={err_b}\nSQL:\n{do_sql}"
            assert notices_a == interp.notices, f"round {r} notices mismatch:\n  A={notices_a}\n  B={interp.notices}\nSQL:\n{do_sql}"
            ta = dump_tables(binary, da)
            tb = dump_tables(binary, db)
            assert ta == tb, f"round {r} table mismatch:\n  A={ta}\n  B={tb}\nSQL:\n{do_sql}"


# ---- 3. Statement Splitters ----

def test_splitters(binary):
    # CLI multi-statement with nested dollar tags, `;`, `$1`, `'`, `--`
    script = "DO $outer$ BEGIN EXECUTE $in$ SELECT $1; -- comment; 'a;b' $in$ USING 1; END $outer$; SELECT 42 AS ans;"
    with tempfile.TemporaryDirectory(prefix="iceblood-do-split-") as d:
        r = run_cli(binary, d, script)
        assert r.returncode == 0, r.stderr
        rows = list(csv.reader(io.StringIO(r.stdout)))
        assert rows == [["ans"], ["42"]], rows

    # dbt adapter script.py splitter
    import importlib.util
    script_path = pathlib.Path(__file__).resolve().parents[2] / "dbt/src/dbt/adapters/iceblood/script.py"
    spec = importlib.util.spec_from_file_location("dbt_iceblood_script", script_path)
    dbt_script = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dbt_script)
    parts = dbt_script.split(script)
    assert len(parts) == 2, parts
    assert parts[0].verb == "DO" and "$outer$" in parts[0].sql, parts[0]
    assert parts[1].verb == "SELECT" and "42" in parts[1].sql, parts[1]


# ---- 4. Cancel & Time Limit over HTTP and PostgreSQL ----

def test_cancel_and_timeout_http_pg(binary):
    with tempfile.TemporaryDirectory(prefix="iceblood-do-cancel-") as d:
        assert run_cli(binary, d, "CREATE TABLE sentinel (id INT)").returncode == 0
        http_port = free_port()
        pg_port = free_port()
        token = "do-cancel-token"
        env = {**os.environ, "ICEBLOOD_TOKEN": token}
        srv = subprocess.Popen(
            [
                binary, "serve", "--no-init", "--allow-writes", "--folder", d,
                "--listen", f"127.0.0.1:{http_port}",
                "--pg-listen", f"127.0.0.1:{pg_port}",
                "--queries", "4", "--workers", "2",
            ],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            for _ in range(100):
                try:
                    req = urllib.request.Request(f"http://127.0.0.1:{http_port}/v1/server", headers={"Authorization": f"Bearer {token}"})
                    with urllib.request.urlopen(req, timeout=1) as resp:
                        if resp.status == 200:
                            break
                except Exception:
                    time.sleep(0.05)

            inf_do = "DO $$ BEGIN BEGIN LOOP NULL; END LOOP; EXCEPTION WHEN OTHERS THEN INSERT INTO sentinel VALUES (1); END; END $$"

            # 4a. HTTP cancel via DELETE /v1/query/<id>
            qid = "cancel-do-http-1"
            http_res = {}
            def run_http():
                req = urllib.request.Request(
                    f"http://127.0.0.1:{http_port}/v1/query",
                    data=inf_do.encode(),
                    headers={"Authorization": f"Bearer {token}", "Content-Type": "text/plain", "Iceblood-Query-Id": qid},
                    method="POST",
                )
                try:
                    with urllib.request.urlopen(req, timeout=10) as resp:
                        http_res["status"] = resp.status
                except urllib.error.HTTPError as e:
                    http_res["status"] = e.code
                    http_res["body"] = e.read().decode(errors="replace")
                except Exception as e:
                    http_res["exc"] = str(e)

            t = threading.Thread(target=run_http)
            t.start()
            time.sleep(0.15)
            creq = urllib.request.Request(
                f"http://127.0.0.1:{http_port}/v1/query/{qid}",
                headers={"Authorization": f"Bearer {token}"},
                method="DELETE",
            )
            with urllib.request.urlopen(creq, timeout=5) as cresp:
                assert cresp.status == 204
            t.join(timeout=5)
            assert not t.is_alive(), "HTTP DO loop did not stop on cancel"
            assert http_res.get("status") == 499 and "57014" in http_res.get("body", ""), http_res

            # 4b. PG statement_timeout + CancelRequest + multi-statement simple query + NoticeResponse + P0001
            try:
                import psycopg
            except ImportError:
                psycopg = None

            if psycopg is not None:
                with psycopg.connect(f"host=127.0.0.1 port={pg_port} user=me password={token} dbname=iceblood", autocommit=True) as conn:
                    # PG statement_timeout on infinite loop (WHEN OTHERS must not catch it)
                    conn.execute("SET statement_timeout = '120ms'")
                    got_to = False
                    try:
                        conn.execute(inf_do)
                    except psycopg.errors.QueryCanceled:
                        got_to = True
                    assert got_to, "PG statement_timeout did not cancel DO loop"
                    conn.execute("SET statement_timeout = '0'")

                    # PG CancelRequest on infinite loop
                    def cancel_soon(c):
                        time.sleep(0.15)
                        c.cancel()
                    ct = threading.Thread(target=cancel_soon, args=(conn,))
                    ct.start()
                    got_cancel = False
                    try:
                        conn.execute(inf_do)
                    except psycopg.errors.QueryCanceled:
                        got_cancel = True
                    ct.join(timeout=5)
                    assert got_cancel, "PG CancelRequest did not cancel DO loop"

                    # PG simple query splitter + NoticeResponse + command tag DO + P0001
                    notices = []
                    conn.add_notice_handler(lambda diag: notices.append((diag.severity_nonlocalized, diag.message_primary)))
                    cur = conn.execute("DO $$ BEGIN RAISE NOTICE 'hello %', 7; END $$;")
                    assert cur.statusmessage == "DO", cur.statusmessage
                    assert notices == [("NOTICE", "hello 7")], notices

                    got_p0001 = False
                    try:
                        conn.execute("DO $$ BEGIN RAISE EXCEPTION 'custom err'; END $$")
                    except psycopg.errors.RaiseException as e:
                        got_p0001 = (e.sqlstate == "P0001" and "custom err" in str(e))
                    assert got_p0001, "RAISE EXCEPTION did not yield P0001 over PG wire"

                    # Verify sentinel table is still empty (WHEN OTHERS never ran on cancel/timeout)
                    assert conn.execute("SELECT count(*) FROM sentinel").fetchone() == (0,)

            # Lost commit race inside DO: inner statement retries on conflict, whole DO block NEVER retries.
            def http_sql(sql_text):
                req = urllib.request.Request(
                    f"http://127.0.0.1:{http_port}/v1/query",
                    data=sql_text.encode(),
                    headers={"Authorization": f"Bearer {token}", "Content-Type": "text/plain"},
                    method="POST",
                )
                with urllib.request.urlopen(req, timeout=30) as resp:
                    return resp.read()

            http_sql("CREATE TABLE t_once (id INT)")
            http_sql("CREATE TABLE t_race (id INT)")
            stop_race = threading.Event()
            race_errs = []

            def racer(base):
                k = 0
                while not stop_race.is_set():
                    try:
                        http_sql(f"INSERT INTO t_race VALUES ({base + k})")
                        k += 1
                    except Exception as e:
                        race_errs.append(str(e))
                        break

            t1 = threading.Thread(target=racer, args=(10000,))
            t2 = threading.Thread(target=racer, args=(20000,))
            t1.start()
            t2.start()
            try:
                http_sql(
                    "DO $$ BEGIN "
                    "INSERT INTO t_once VALUES (1); "
                    "FOR i IN 1..15 LOOP INSERT INTO t_race VALUES (i); END LOOP; "
                    "END $$"
                )
            finally:
                stop_race.set()
                t1.join(timeout=10)
                t2.join(timeout=10)
            assert not race_errs, f"racer errors: {race_errs}"
            r_once = run_cli(binary, d, "SELECT count(*) FROM t_once")
            assert r_once.returncode == 0, r_once.stderr
            once_rows = list(csv.reader(io.StringIO(r_once.stdout)))
            assert once_rows[1] == ["1"], f"DO block retried on commit race! t_once={once_rows}"
            r_loop = run_cli(binary, d, "SELECT count(*) FROM t_race WHERE id BETWEEN 1 AND 15")
            assert r_loop.returncode == 0, r_loop.stderr
            loop_rows = list(csv.reader(io.StringIO(r_loop.stdout)))
            assert loop_rows[1] == ["15"], f"loop inserts missing: {loop_rows}"

            # Failed CTAS inside EXCEPTION WHEN OTHERS leaves no half-made table behind.
            http_sql(
                "DO $$ BEGIN "
                "CREATE TABLE half_t AS SELECT CAST('bad' AS INT) AS x; "
                "EXCEPTION WHEN OTHERS THEN INSERT INTO t_once VALUES (2); "
                "END $$"
            )
            r_after = run_cli(binary, d, "SELECT count(*) FROM t_once")
            assert r_after.returncode == 0, r_after.stderr
            once_after = list(csv.reader(io.StringIO(r_after.stdout)))
            assert once_after[1] == ["2"], once_after
            got_missing = False
            try:
                http_sql("SELECT * FROM half_t")
            except urllib.error.HTTPError as e:
                got_missing = (e.code == 404)
            assert got_missing, "half_t should not exist after failed CTAS caught by WHEN OTHERS"
        finally:
            srv.terminate()
            srv.wait(timeout=5)


# ---- 5. Live PostgreSQL 17 Comparison ----

def find_postgres_bin():
    for pat in ("/usr/lib/postgresql/*/bin", "/usr/local/bin", "/usr/bin"):
        for d in sorted(glob.glob(pat), reverse=True):
            if os.path.exists(os.path.join(d, "postgres")) and os.path.exists(os.path.join(d, "initdb")):
                return d
    return None


def test_compare_with_postgres(binary):
    pg_bin = find_postgres_bin()
    if not pg_bin:
        return False
    try:
        import psycopg
    except ImportError:
        return False

    # PostgreSQL refuses to run as root; run via su - postgres when uid == 0.
    is_root = os.geteuid() == 0
    pg_dir = tempfile.mkdtemp(prefix="iceblood-pg-cmp-")
    ib_dir = tempfile.mkdtemp(prefix="iceblood-ib-cmp-")
    pg_proc = None
    ib_proc = None
    try:
        if is_root:
            os.chmod(pg_dir, 0o777)
            data_dir = os.path.join(pg_dir, "data")
            subprocess.run(["su", "-", "postgres", "-c", f"{pg_bin}/initdb -D {data_dir} -A trust --no-locale -E UTF8"], check=True, capture_output=True)
        else:
            data_dir = os.path.join(pg_dir, "data")
            subprocess.run([f"{pg_bin}/initdb", "-D", data_dir, "-A", "trust", "--no-locale", "-E", "UTF8"], check=True, capture_output=True)

        pg_port = free_port()
        ib_port = free_port()
        ib_http = free_port()
        pg_cmd = f"{pg_bin}/postgres -D {data_dir} -p {pg_port} -k {pg_dir} -h 127.0.0.1"
        if is_root:
            pg_proc = subprocess.Popen(["su", "-", "postgres", "-c", pg_cmd], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        else:
            pg_proc = subprocess.Popen(pg_cmd.split(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        token = "pg-cmp-token"
        ib_proc = subprocess.Popen(
            [binary, "serve", "--no-init", "--allow-writes", "--folder", ib_dir, "--listen", f"127.0.0.1:{ib_http}", "--pg-listen", f"127.0.0.1:{ib_port}"],
            env={**os.environ, "ICEBLOOD_TOKEN": token}, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )

        # Wait for both servers
        pg_user = "postgres" if is_root else os.environ.get("USER", "postgres")
        pg_conn = None
        for _ in range(100):
            try:
                pg_conn = psycopg.connect(f"host=127.0.0.1 port={pg_port} user={pg_user} dbname=postgres", autocommit=True)
                break
            except Exception:
                time.sleep(0.1)
        assert pg_conn is not None, "could not connect to local postgres"

        ib_conn = None
        for _ in range(100):
            try:
                ib_conn = psycopg.connect(f"host=127.0.0.1 port={ib_port} user=me password={token} dbname=iceblood", autocommit=True)
                break
            except Exception:
                time.sleep(0.1)
        assert ib_conn is not None, "could not connect to iceblood pg"

        pg_notices, ib_notices = [], []
        pg_conn.add_notice_handler(lambda d: pg_notices.append((d.severity_nonlocalized, d.message_primary)))
        ib_conn.add_notice_handler(lambda d: ib_notices.append((d.severity_nonlocalized, d.message_primary)))

        # Compare non-transaction-dependent programs + #1745 examples + quoting/format + control flow + SQLSTATEs
        setup_stmts = [
            "CREATE TABLE a (i INT)",
            "CREATE TABLE b (i INT)",
            "CREATE TABLE todo (name VARCHAR)",
            'CREATE TABLE "select" (i INT)',
            "CREATE TABLE out_t (k VARCHAR, v VARCHAR)",
            "INSERT INTO todo VALUES ('a'), ('select')",
        ]
        for s in setup_stmts:
            pg_conn.execute(s)
            ib_conn.execute(s)

        # Compare quote_ident / quote_literal / quote_nullable
        q_sql = "SELECT quote_ident('orders'), quote_ident('select'), quote_ident('A B'), quote_ident('a\"b'), quote_literal('a''b'), quote_literal('a\\b'), quote_nullable(NULL), quote_nullable('hi')"
        assert pg_conn.execute(q_sql).fetchall() == ib_conn.execute(q_sql).fetchall()

        do_programs = [
            # Issue #1745 examples
            "DO $$ BEGIN IF (SELECT count(*) FROM a) = 0 THEN INSERT INTO a VALUES (1); END IF; END $$",
            "DO $$ DECLARE t TEXT; BEGIN FOR t IN SELECT name FROM todo LOOP EXECUTE format('INSERT INTO %I VALUES (1)', t); END LOOP; END $$",
            # PG format, loops, shadowing, RECORD, SELECT INTO, PERFORM, GET DIAGNOSTICS, FOUND, RAISE NOTICE
            """
            DO $$
            <<outer_b>>
            DECLARE
                s INT := 0;
                n INT := 0;
                r RECORD;
                x INT := 5;
                f TEXT;
            BEGIN
                FOR i IN 1..7 BY 2 LOOP s := s + i; END LOOP;
                FOR j IN REVERSE 5..3 LOOP s := s + j; END LOOP;
                INSERT INTO out_t VALUES ('s', CAST(s AS VARCHAR));
                f := format('%2$s-%1$I-%L-%s-%%', 'select', 'val', 'a''b', NULL);
                INSERT INTO out_t VALUES ('fmt', f);
                SELECT 42 AS k, 'ok' AS m INTO STRICT r;
                INSERT INTO out_t VALUES ('rec', r.m || ':' || CAST(r.k AS VARCHAR));
                PERFORM i FROM a;
                GET DIAGNOSTICS n = ROW_COUNT;
                INSERT INTO out_t VALUES ('rc', CAST(n AS VARCHAR) || ':' || CAST(FOUND AS VARCHAR));
                DECLARE x INT := 77;
                BEGIN
                    INSERT INTO out_t VALUES ('in_x', CAST(x AS VARCHAR));
                    INSERT INTO out_t VALUES ('out_x', CAST(outer_b.x AS VARCHAR));
                END;
                FOR r IN EXECUTE 'SELECT i FROM a ORDER BY i' LOOP
                    s := s + r.i;
                END LOOP;
                INSERT INTO out_t VALUES ('after_for', CAST(s AS VARCHAR));
                RAISE NOTICE 'done s=%', s;
            END outer_b $$
            """,
        ]
        for prog in do_programs:
            c1 = pg_conn.execute(prog)
            c2 = ib_conn.execute(prog)
            assert c1.statusmessage == c2.statusmessage == "DO", (c1.statusmessage, c2.statusmessage)

        assert pg_notices == ib_notices, (pg_notices, ib_notices)
        for tbl in ("a", "b", '"select"'):
            assert pg_conn.execute(f"SELECT i FROM {tbl} ORDER BY i").fetchall() == ib_conn.execute(f"SELECT i FROM {tbl} ORDER BY i").fetchall()
        pg_out = pg_conn.execute("SELECT k, v FROM out_t ORDER BY k, v").fetchall()
        ib_out = ib_conn.execute("SELECT k, v FROM out_t ORDER BY k, v").fetchall()
        assert pg_out == ib_out, f"PG={pg_out}\nIB={ib_out}"

        # Compare error SQLSTATEs: P0001, P0002, P0003, 22004
        err_progs = [
            ("DO $$ BEGIN RAISE EXCEPTION 'boom'; END $$", "P0001"),
            ("DO $$ DECLARE x INT; BEGIN SELECT i INTO STRICT x FROM a WHERE i = 999; END $$", "P0002"),
            ("DO $$ DECLARE x INT; BEGIN SELECT i INTO STRICT x FROM a; END $$", "P0003"),
            ("DO $$ DECLARE x TEXT; BEGIN x := format('%I', NULL); END $$", "22004"),
            ("DO $$ DECLARE z INT := 5; r INT; BEGIN EXECUTE 'SELECT z' INTO r; END $$", "42703"),
            ("DO $$ DECLARE only_var INT := 7; BEGIN CREATE OR REPLACE VIEW v_bad_pg AS SELECT only_var; END $$", "42703"),
        ]
        for prog, want_code in err_progs:
            c_pg, c_ib = None, None
            try:
                pg_conn.execute(prog)
            except psycopg.Error as e:
                c_pg = e.sqlstate
            try:
                ib_conn.execute(prog)
            except psycopg.Error as e:
                c_ib = e.sqlstate
            assert c_pg == c_ib == want_code, (prog, c_pg, c_ib, want_code)

        pg_conn.close()
        ib_conn.close()
        return True
    finally:
        if pg_proc is not None:
            pg_proc.terminate()
            try:
                pg_proc.wait(timeout=5)
            except Exception:
                pg_proc.kill()
        if ib_proc is not None:
            ib_proc.terminate()
            try:
                ib_proc.wait(timeout=5)
            except Exception:
                ib_proc.kill()
        shutil.rmtree(pg_dir, ignore_errors=True)
        shutil.rmtree(ib_dir, ignore_errors=True)


# ---- 6. Review Regressions: EXECUTE var hiding, nextval race, notice memory cap, IDENTIFIER(var) ----

def test_execute_hides_block_vars(binary):
    with tempfile.TemporaryDirectory(prefix="iceblood-do-exec-hide-") as d:
        assert run_cli(binary, d, "CREATE TABLE log_t (k VARCHAR, v INT)").returncode == 0

        # EXECUTE, EXECUTE INTO, and FOR ... IN EXECUTE must NOT see block variables.
        for bad in [
            "DO $$ DECLARE z INT := 5; BEGIN EXECUTE 'SELECT z'; END $$",
            "DO $$ DECLARE z INT := 5; r INT; BEGIN EXECUTE 'SELECT z' INTO r; END $$",
            "DO $$ DECLARE z INT := 5; BEGIN FOR r IN EXECUTE 'SELECT z' LOOP NULL; END LOOP; END $$",
        ]:
            res = run_cli(binary, d, bad)
            assert res.returncode != 0, f"expected EXECUTE to hide block var z: {bad}"

        # Restore block vars on every exit path: caught EXCEPTION, USING, query-making expr, and FOR loop body.
        prog = """
            DO $$
            DECLARE
                z INT := 5;
                r INT := 0;
                q TEXT := 'SELECT $1 + 10 AS v';
            BEGIN
                BEGIN
                    EXECUTE 'SELECT z' INTO r;
                EXCEPTION WHEN OTHERS THEN
                    -- Block vars must be restored inside the handler too.
                    INSERT INTO log_t VALUES ('caught_z', z);
                END;
                INSERT INTO log_t VALUES ('after_z', z);
                -- Query-making expression and USING still see block vars.
                EXECUTE (CASE WHEN z = 5 THEN q ELSE 'SELECT 0' END) INTO STRICT r USING z;
                INSERT INTO log_t VALUES ('using_r', r);
                -- FOR ... IN EXECUTE hides block vars from dynamic query, restores them for loop body.
                FOR rec IN EXECUTE 'SELECT $1 * 2 AS v' USING z LOOP
                    INSERT INTO log_t VALUES ('for_body', rec.v + z);
                END LOOP;
            END $$;
        """
        res = run_cli(binary, d, prog)
        assert res.returncode == 0, res.stderr
        assert cli_rows(binary, d, "SELECT k, v FROM log_t ORDER BY k") == [
            ["after_z", "5"],
            ["caught_z", "5"],
            ["for_body", "15"],
            ["using_r", "15"],
        ]


def test_nextval_race_pg(binary):
    try:
        import psycopg
    except ImportError:
        return
    with tempfile.TemporaryDirectory(prefix="iceblood-do-seqrace-") as d:
        assert run_cli(binary, d, "CREATE SEQUENCE sq; CREATE TABLE seq_hits (v BIGINT)").returncode == 0
        pg_port = free_port()
        http_port = free_port()
        token = "seq-race-tok"
        env = {**os.environ, "ICEBLOOD_TOKEN": token}
        srv = subprocess.Popen(
            [
                binary, "serve", "--no-init", "--allow-writes", "--folder", d,
                "--listen", f"127.0.0.1:{http_port}",
                "--pg-listen", f"127.0.0.1:{pg_port}",
                "--queries", "8", "--workers", "2",
            ],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            for _ in range(100):
                try:
                    req = urllib.request.Request(f"http://127.0.0.1:{http_port}/v1/server", headers={"Authorization": f"Bearer {token}"})
                    with urllib.request.urlopen(req, timeout=1) as resp:
                        if resp.status == 200:
                            break
                except Exception:
                    time.sleep(0.05)

            # 6 concurrent psycopg sessions each run a 10-iteration nextval assignment loop 5 times (300 total).
            do_sql = """
                DO $$
                DECLARE x BIGINT;
                BEGIN
                    FOR k IN 1..10 LOOP
                        x := nextval('sq');
                        INSERT INTO seq_hits VALUES (x);
                    END LOOP;
                END $$
            """
            barrier = threading.Barrier(6)
            errors = []

            def worker(wid):
                try:
                    with psycopg.connect(f"host=127.0.0.1 port={pg_port} user=me password={token} dbname=iceblood", autocommit=True) as conn:
                        barrier.wait(timeout=15)
                        for _ in range(5):
                            conn.execute(do_sql)
                except Exception as e:
                    errors.append((wid, type(e).__name__, str(e)))

            threads = [threading.Thread(target=worker, args=(i,)) for i in range(6)]
            for t in threads:
                t.start()
            for t in threads:
                t.join(timeout=120)
            assert not errors, f"nextval race errors: {errors}"

            with psycopg.connect(f"host=127.0.0.1 port={pg_port} user=me password={token} dbname=iceblood", autocommit=True) as conn:
                total, distinct = conn.execute("SELECT count(*), count(DISTINCT v) FROM seq_hits").fetchone()
                assert total == 300 and distinct == 300, (total, distinct)

                # Also exercise nextval in IF, WHILE, RAISE, USING, SELECT INTO, PERFORM, FOR query, and inside BEGIN..COMMIT.
                conn.execute("CREATE TABLE seq_forms (v BIGINT)")
                forms_do = """
                    DO $$
                    DECLARE a BIGINT; b BIGINT; c BIGINT;
                    BEGIN
                        IF nextval('sq') > 0 THEN INSERT INTO seq_forms VALUES (1); END IF;
                        SELECT nextval('sq') INTO STRICT a;
                        INSERT INTO seq_forms VALUES (a);
                        PERFORM nextval('sq');
                        EXECUTE 'INSERT INTO seq_forms VALUES ($1)' USING nextval('sq');
                        FOR r IN SELECT nextval('sq') AS v LOOP
                            INSERT INTO seq_forms VALUES (r.v);
                        END LOOP;
                        RAISE NOTICE 'n=%', nextval('sq');
                        b := 0;
                        WHILE b < 1 AND nextval('sq') > 0 LOOP
                            b := b + 1;
                        END LOOP;
                    END $$
                """
                conn.execute(forms_do)
                # Inside explicit transaction: nextval takes ahead and commits cleanly.
                conn.execute("BEGIN")
                conn.execute("DO $$ DECLARE x BIGINT; BEGIN x := nextval('sq'); INSERT INTO seq_forms VALUES (x); END $$")
                conn.execute("COMMIT")
                assert conn.execute("SELECT count(*) FROM seq_forms").fetchone() == (5,)
        finally:
            srv.terminate()
            srv.wait(timeout=5)


def test_notice_memory_limit(binary):
    with tempfile.TemporaryDirectory(prefix="iceblood-do-noticemem-") as d:
        assert run_cli(binary, d, "CREATE TABLE sentinel (id INT)").returncode == 0
        spam_do = """
            DO $$
            BEGIN
                BEGIN
                    LOOP
                        RAISE NOTICE '%', repeat('x', 1000);
                    END LOOP;
                EXCEPTION WHEN OTHERS THEN
                    INSERT INTO sentinel VALUES (1);
                END;
            END $$
        """
        # CLI with --memory 100 must fail with out-of-memory quickly (not caught by WHEN OTHERS) and keep RSS bounded.
        r_cli = run_cli(binary, d, spam_do, extra_args=("--memory", "100"), timeout=60)
        assert r_cli.returncode != 0, "expected CLI notice flood to fail on memory limit"
        assert "out of memory" in r_cli.stderr.lower(), r_cli.stderr
        assert cli_rows(binary, d, "SELECT count(*) FROM sentinel") == [["0"]]

        # Server with --memory 150 must fail with SQLSTATE 53200, stay near the limit, and keep serving afterward.
        try:
            import psycopg
        except ImportError:
            return
        pg_port = free_port()
        http_port = free_port()
        token = "notice-mem-tok"
        env = {**os.environ, "ICEBLOOD_TOKEN": token}
        srv = subprocess.Popen(
            [
                binary, "serve", "--no-init", "--allow-writes", "--folder", d,
                "--listen", f"127.0.0.1:{http_port}",
                "--pg-listen", f"127.0.0.1:{pg_port}",
                "--memory", "150", "--queries", "2", "--workers", "2",
            ],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            for _ in range(100):
                try:
                    req = urllib.request.Request(f"http://127.0.0.1:{http_port}/v1/server", headers={"Authorization": f"Bearer {token}"})
                    with urllib.request.urlopen(req, timeout=1) as resp:
                        if resp.status == 200:
                            break
                except Exception:
                    time.sleep(0.05)

            with psycopg.connect(f"host=127.0.0.1 port={pg_port} user=me password={token} dbname=iceblood", autocommit=True) as conn:
                conn.execute("SET statement_timeout = '15s'")
                got_oom = False
                try:
                    conn.execute(spam_do)
                except psycopg.Error as e:
                    got_oom = (e.sqlstate == "53200")
                    assert got_oom, f"expected 53200 out of memory, got {e.sqlstate}: {e}"
                assert got_oom, "server notice flood did not fail with OOM"

                # Check Linux RSS of server + child engine stays near the 150 MB limit (well under 400 MB).
                if sys.platform == "linux":
                    rss_mb = 0.0
                    for stat in glob.glob("/proc/[0-9]*/stat"):
                        try:
                            parts = open(stat).read().rsplit(")", 1)[1].split()
                            pid_i = int(stat.split("/")[2])
                            ppid_i = int(parts[1])
                            if pid_i == srv.pid or ppid_i == srv.pid:
                                m = open(stat + "m").read().split()
                                rss_mb += (int(m[1]) - int(m[2])) * 4096 / 1_000_000
                        except (OSError, IndexError, ValueError):
                            pass
                    assert rss_mb < 350, f"server RSS grew too high after notice OOM: {rss_mb:.1f} MB"

                # Server continues serving normally and WHEN OTHERS did not catch OOM.
                assert conn.execute("SELECT 42").fetchone() == (42,)
                assert conn.execute("SELECT count(*) FROM sentinel").fetchone() == (0,)
        finally:
            srv.terminate()
            srv.wait(timeout=5)


def test_identifier_with_block_vars(binary):
    with tempfile.TemporaryDirectory(prefix="iceblood-do-identvar-") as d:
        setup = """
            CREATE TABLE zz (id INT);
            CREATE TABLE tbl (id INT);
            INSERT INTO tbl VALUES (99);
            CREATE TABLE identifier (a INT);
            CREATE TABLE todo (name VARCHAR);
            INSERT INTO todo VALUES ('zz');
            CREATE TABLE out_n (k VARCHAR, v BIGINT);
        """
        assert run_cli(binary, d, setup).returncode == 0

        # Inside a DO block, a bare name in IDENTIFIER(...) matching a visible block variable resolves to that variable
        # across FROM, INSERT (VALUES, column list, SELECT, lowercase `identifier (tbl)`), UPDATE, DELETE, CTAS, VIEW, DROP.
        prog = """
            DO $$
            DECLARE
                tbl TEXT := 'zz';
                tmp_t TEXT := 'zz_copy';
                tmp_v TEXT := 'zz_view';
                n BIGINT := 0;
            BEGIN
                INSERT INTO IDENTIFIER(tbl) VALUES (9);
                INSERT INTO IDENTIFIER(tbl) SELECT 10;
                INSERT INTO IDENTIFIER(tbl) (id) VALUES (11);
                INSERT INTO identifier (tbl) VALUES (12);
                UPDATE IDENTIFIER(tbl) SET id = 109 WHERE id = 9;
                DELETE FROM IDENTIFIER(tbl) WHERE id = 10;
                SELECT count(*) INTO STRICT n FROM IDENTIFIER(tbl);
                INSERT INTO out_n VALUES ('zz_cnt', n);

                CREATE TABLE IDENTIFIER(tmp_t) AS SELECT id FROM IDENTIFIER(tbl);
                CREATE VIEW IDENTIFIER(tmp_v) AS SELECT sum(id) AS s FROM zz_copy;
                SELECT s INTO STRICT n FROM IDENTIFIER(tmp_v);
                INSERT INTO out_n VALUES ('view_sum', n);
                DROP VIEW IDENTIFIER(tmp_v);
                DROP TABLE IDENTIFIER(tmp_t);

                -- Record field in FOR loop with IDENTIFIER(r.name)
                FOR r IN SELECT name FROM todo LOOP
                    INSERT INTO IDENTIFIER(r.name) VALUES (20);
                    SELECT count(*) INTO STRICT n FROM IDENTIFIER(r.name);
                    INSERT INTO out_n VALUES ('for_cnt', n);
                END LOOP;

                -- Plain query_table(tbl) keeps DuckDB's meaning (reads table `tbl`, not `'zz'`).
                SELECT id INTO STRICT n FROM query_table(tbl);
                INSERT INTO out_n VALUES ('qt_tbl', n);

                -- Without a block variable named `a`, `INSERT INTO identifier (a)` keeps inserting into table `identifier`.
                INSERT INTO identifier (a) VALUES (7);
            END $$;
        """
        r = run_cli(binary, d, prog)
        assert r.returncode == 0, r.stderr
        assert cli_rows(binary, d, "SELECT id FROM zz ORDER BY id") == [["11"], ["12"], ["20"], ["109"]]
        assert cli_rows(binary, d, "SELECT a FROM identifier ORDER BY a") == [["7"]]
        assert cli_rows(binary, d, "SELECT k, v FROM out_n ORDER BY k") == [
            ["for_cnt", "4"],
            ["qt_tbl", "99"],
            ["view_sum", "132"],
            ["zz_cnt", "3"],
        ]


def test_views_and_parsed_view_cache(binary):
    with tempfile.TemporaryDirectory(prefix="iceblood-do-views-") as d:
        # Run in a single CLI session so Lake.parsed_views is shared across all statements.
        script = """
            CREATE TABLE vt1 (x INT);
            INSERT INTO vt1 VALUES (10);
            CREATE TABLE vt2 (x INT);
            INSERT INTO vt2 VALUES (20);
            CREATE TABLE vres (k VARCHAR, v INT);
            CREATE VIEW v1 AS SELECT x FROM vt1;
            CREATE VIEW v2 AS SELECT x FROM vt2;

            -- 1. v1 read FIRST inside DO (while block var x := 999 is live), THEN outside:
            --    view column wins and parsed_views never captures block var x.
            DO $$
            DECLARE x INT := 999; got INT;
            BEGIN
                SELECT x INTO STRICT got FROM v1;
                INSERT INTO vres VALUES ('v1_in_first', got);
            END $$;
            INSERT INTO vres SELECT 'v1_out_after', x FROM v1;

            -- 2. v2 read FIRST outside (populates parsed_views), THEN inside DO (with x := 888):
            INSERT INTO vres SELECT 'v2_out_first', x FROM v2;
            DO $$
            DECLARE x INT := 888; got INT;
            BEGIN
                SELECT x INTO STRICT got FROM v2;
                INSERT INTO vres VALUES ('v2_in_after', got);
            END $$;

            -- 3. Replace v1 inside DO: parsed_views is invalidated for both inner and outer reads.
            DO $$
            DECLARE x INT := 777; got INT;
            BEGIN
                CREATE OR REPLACE VIEW v1 AS SELECT x + 100 AS x FROM vt1;
                SELECT x INTO STRICT got FROM v1;
                INSERT INTO vres VALUES ('v1_rep_in', got);
            END $$;
            INSERT INTO vres SELECT 'v1_rep_out', x FROM v1;
        """
        r = run_cli(binary, d, script)
        assert r.returncode == 0, r.stderr
        assert cli_rows(binary, d, "SELECT k, v FROM vres ORDER BY k") == [
            ["v1_in_first", "10"],
            ["v1_out_after", "10"],
            ["v1_rep_in", "110"],
            ["v1_rep_out", "110"],
            ["v2_in_after", "20"],
            ["v2_out_first", "20"],
        ]

        # 4. PostgreSQL rule: a view's text NEVER sees block variables (neither when created nor when read).
        bad_create = "DO $$ DECLARE only_var INT := 7; BEGIN CREATE OR REPLACE VIEW v_bad AS SELECT only_var; END $$"
        assert run_cli(binary, d, bad_create).returncode != 0, "CREATE VIEW inside DO must not see block var"
        bad_temp = "DO $$ DECLARE only_var INT := 7; BEGIN CREATE OR REPLACE TEMP VIEW v_tbad AS SELECT only_var; END $$"
        assert run_cli(binary, d, bad_temp).returncode != 0, "CREATE TEMP VIEW inside DO must not see block var"

        # 5. Stale view whose referenced column was dropped must NOT resolve that column to a DO block variable.
        stale_setup = """
            CREATE TABLE vt_drop (id INT, dropped_c INT);
            INSERT INTO vt_drop VALUES (1, 50);
            CREATE VIEW v_stale AS SELECT dropped_c FROM vt_drop;
            ALTER TABLE vt_drop DROP COLUMN dropped_c;
        """
        assert run_cli(binary, d, stale_setup).returncode == 0
        read_stale = "DO $$ DECLARE dropped_c INT := 777; got INT; BEGIN SELECT dropped_c INTO got FROM v_stale; END $$"
        assert run_cli(binary, d, read_stale).returncode != 0, "reading stale view inside DO must not bind block var"


# ---- 7. 5M-row FOR loop under --memory 200MB ----

def test_memory_5m_rows(binary):
    with tempfile.TemporaryDirectory(prefix="iceblood-do-mem-") as d:
        assert run_cli(binary, d, "CREATE TABLE hits (v BIGINT)").returncode == 0
        t0 = time.monotonic()
        r_plain = run_cli(binary, d, "SELECT count(*) FROM range(5000000)", extra_args=("--memory", "200"), timeout=120)
        t_plain = time.monotonic() - t0
        assert r_plain.returncode == 0, r_plain.stderr
        assert "5000000" in r_plain.stdout, r_plain.stdout

        do_5m = """
            DO $$
            DECLARE cnt BIGINT := 0;
            BEGIN
                FOR r IN SELECT range AS v FROM range(5000000) LOOP
                    cnt := cnt + 1;
                    IF r.v = 0 OR r.v = 4999999 THEN
                        INSERT INTO hits VALUES (r.v);
                    END IF;
                END LOOP;
                INSERT INTO hits VALUES (cnt);
            END $$;
        """
        t1 = time.monotonic()
        r_do = run_cli(binary, d, do_5m, extra_args=("--memory", "200"), timeout=180)
        t_do = time.monotonic() - t1
        assert r_do.returncode == 0, r_do.stderr
        assert cli_rows(binary, d, "SELECT v FROM hits ORDER BY v") == [["0"], ["4999999"], ["5000000"]]
        print(f"do_blocks memory: plain 5M={t_plain:.2f}s, DO FOR 5M under 200MB={t_do:.2f}s", flush=True)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    flags = {a for a in sys.argv[1:] if a.startswith("--")}
    binary = args[0]
    seed = int(args[1]) if len(args) > 1 else 1
    rounds = int(args[2]) if len(args) > 2 else 20

    test_issue_1745_examples(binary)
    test_random_differential(binary, seed, rounds)
    test_splitters(binary)
    test_cancel_and_timeout_http_pg(binary)
    test_execute_hides_block_vars(binary)
    test_nextval_race_pg(binary)
    test_notice_memory_limit(binary)
    test_identifier_with_block_vars(binary)
    test_views_and_parsed_view_cache(binary)
    pg_ok = test_compare_with_postgres(binary)
    if "--memory" in flags:
        test_memory_5m_rows(binary)
    print(f"do_blocks: {rounds} rounds + #1745 + splitters + cancel/timeout + regressions{' + postgres' if pg_ok else ''} passed")


if __name__ == "__main__":
    main()
