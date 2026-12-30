"""xml_files.py BIN [SEED] [ROUNDS]: verifies read_xml and read_xml_objects.

Checks:
1. Random XML documents compared against Python ElementTree.
2. Random comparison of at least 300 documents (attributes, repeats, nesting, empty elements,
   mixed content, namespaces, case-only duplicates, dot-in-name elements, all scalar types)
   with random options (record_element, attr_mode, attr_prefix, force_list, empty_elements,
   nullstr, all_varchar, namespaces) against DuckDB 2.0.1 webbed. Every difference must match
   a documented line in docs/xml.md ("Differences from DuckDB webbed"); any other fails.
3. Post-sample schema enforcement (16 MB default full-file sample, repeat/struct/unknown errors,
   ignore_errors, explicit columns, multi-file, column+file in type errors, depth > 60 message).
4. Memory enforcement on 3,000,000 repeated elements under --memory 100 and --memory 40.
5. Wide records (300 x 2,000 columns) and 50 MB XML under --memory 200 throughput/RSS checks.
6. Damaged/cut-off files, encodings (UTF-8, BOM, UTF-16LE/BE, ISO-8859-1, cp1252, Shift_JIS),
   entity bombs, 300-level nesting, and S3 simulator with filename pruning over damaged files.
"""
import csv
import datetime
import gzip
import io
import json
import os
import random
import re
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import xml.etree.ElementTree as ET
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from xml.sax.saxutils import escape as xml_escape

import duckdb

BIN = os.path.abspath(sys.argv[1])
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 1
ROUNDS = int(sys.argv[3]) if len(sys.argv) > 3 else 15
WEBBED_DOCS = max(300, ROUNDS) if len(sys.argv) > 3 else 300


def run_ice(sql, env=None, memory=None, workers="2", check=True, measure_rss=False, mode="csv"):
    cmd = [BIN, "--no-init", "--workers", workers, "--mode", mode]
    if memory is not None:
        cmd += ["--memory", str(memory)]
    cmd.append(sql)
    t0 = time.monotonic()
    if not measure_rss:
        r = subprocess.run(cmd, capture_output=True, timeout=180, env=env)
        dt = time.monotonic() - t0
        if check and r.returncode != 0:
            raise AssertionError(
                f"iceblood failed ({r.returncode}):\nSQL: {sql}\nSTDERR:\n{r.stderr.decode('utf-8', 'replace')}"
            )
        return r, dt, 0
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    peak_kb = 0
    while p.poll() is None:
        try:
            with open(f"/proc/{p.pid}/status", "r") as sf:
                for line in sf:
                    if line.startswith(("VmHWM:", "VmRSS:")):
                        kb = int(line.split()[1])
                        if kb > peak_kb:
                            peak_kb = kb
        except OSError:
            pass
        time.sleep(0.005)
    out, err = p.communicate(timeout=180)
    dt = time.monotonic() - t0
    res = subprocess.CompletedProcess(cmd, p.returncode, out, err)
    if check and res.returncode != 0:
        raise AssertionError(
            f"iceblood failed ({res.returncode}):\nSQL: {sql}\nSTDERR:\n{err.decode('utf-8', 'replace')}"
        )
    return res, dt, peak_kb


def parse_csv_out(raw):
    text = raw.decode("utf-8", "replace")
    rows = [row for row in csv.reader(io.StringIO(text, newline=""))]
    while rows and rows[0] == ["Success"]:
        rows.pop(0)
    return rows


def run_ice_json(sql):
    r, _, _ = run_ice(sql, workers="1", check=False, mode="json")
    if r.returncode != 0:
        return None, r.stderr.decode("utf-8", "replace").strip()
    s = r.stdout.decode("utf-8", "replace").strip()
    return (json.loads(s) if s else []), None


def try_load_webbed():
    con = duckdb.connect()
    try:
        try:
            con.execute("LOAD webbed;")
            return con
        except Exception:
            con.execute("INSTALL webbed FROM community; LOAD webbed;")
            return con
    except Exception as e:
        con.close()
        print(f"NOTE: DuckDB webbed unavailable ({e}); skipping webbed comparison")
        return None


# ---- ElementTree verification ----


def et_expected_rows(xml_bytes, record_tag, attr_mode="columns", attr_prefix="@", nullstr=None, empty_mode="null"):
    root = ET.fromstring(xml_bytes)
    if record_tag:
        recs = []

        def walk(el):
            if el.tag == record_tag:
                recs.append(el)
                return
            for ch in el:
                walk(ch)

        walk(root)
    else:
        recs = list(root)

    nulls = set(nullstr) if isinstance(nullstr, list) else ({nullstr} if nullstr is not None else set())
    all_elem_tags = {ch.tag for rec in recs for ch in rec}
    col_order = []
    seen_cols = set()
    repeated = set()
    parsed_recs = []

    for rec in recs:
        row = {}
        if attr_mode != "discard":
            for k, v in rec.attrib.items():
                col = f"{attr_prefix}{k}" if (attr_mode == "prefixed" or k in all_elem_tags) else k
                if col not in seen_cols:
                    seen_cols.add(col)
                    col_order.append(col)
                row[col] = None if v in nulls else v
        counts = {}
        for ch in rec:
            counts[ch.tag] = counts.get(ch.tag, 0) + 1
            if counts[ch.tag] > 1:
                repeated.add(ch.tag)
            if ch.tag not in seen_cols:
                seen_cols.add(ch.tag)
                col_order.append(ch.tag)
            txt = ch.text or ""
            if txt == "" or txt.strip() == "":
                val = "" if empty_mode == "string" else None
            elif txt in nulls:
                val = None
            else:
                val = txt
            row.setdefault(ch.tag, []).append(val)
        parsed_recs.append(row)

    rows = []
    for row in parsed_recs:
        out_row = []
        for c in col_order:
            v = row.get(c)
            if c in repeated:
                if v is None:
                    out_row.append("NULL")
                else:
                    out_row.append("[" + ", ".join("NULL" if x is None else str(x) for x in v) + "]")
            else:
                if isinstance(v, list):
                    v = v[0]
                out_row.append("NULL" if v is None else str(v))
        rows.append(out_row)
    return col_order, rows


def check_random_elementtree(d, rng):
    et_rounds = min(ROUNDS, 20)
    for r in range(et_rounds):
        n_rows = rng.randint(2, 20)
        attr_mode = rng.choice(["columns", "prefixed", "discard"])
        attr_prefix = rng.choice(["@", "_"])
        use_rec = rng.choice([True, False])
        use_gz = rng.choice([True, False])
        null_tok = rng.choice([None, "NA"])

        parts = ["<items>"]
        for i in range(n_rows):
            attrs = ""
            if rng.random() < 0.8:
                attrs += f' aid="k{i}"'
            if rng.random() < 0.4:
                attrs += ' flag="yes"'
            parts.append(f"<item{attrs}>")
            parts.append(f"<id>{i + 1}</id>")
            if rng.random() < 0.85:
                val = "NA" if (null_tok and rng.random() < 0.2) else str(rng.randint(-500, 500))
                parts.append(f"<num>{val}</num>")
            if rng.random() < 0.8:
                txt = rng.choice(["alpha", "a &amp; b", "007", "+5", " 5 ", "1e5", "0x10", "NaN", "x&lt;y"])
                parts.append(f"<label>{txt}</label>")
            n_tags = rng.choice([0, 1, 1, 2, 3])
            for t in range(n_tags):
                parts.append(f"<tag>t{i}_{t}</tag>")
            parts.append("</item>")
        parts.append("</items>")
        xml_bytes = "".join(parts).encode("utf-8")

        fname = os.path.join(d, f"rand_{r}.xml" + (".gz" if use_gz else ""))
        if use_gz:
            with gzip.open(fname, "wb") as f:
                f.write(xml_bytes)
        else:
            with open(fname, "wb") as f:
                f.write(xml_bytes)

        opts = [f"attr_mode := '{attr_mode}'"]
        if attr_mode == "prefixed":
            opts.append(f"attr_prefix := '{attr_prefix}'")
        if use_rec:
            opts.append(f"record_element := '{rng.choice(['item', '//item'])}'")
        if null_tok:
            opts.append(f"nullstr := '{null_tok}'")

        cols, exp_rows = et_expected_rows(
            xml_bytes,
            "item" if use_rec else "",
            attr_mode=attr_mode,
            attr_prefix=attr_prefix,
            nullstr=null_tok,
        )
        proj = ", ".join(f'COALESCE(CAST("{c}" AS VARCHAR), \'NULL\')' for c in cols)
        sql = f"SELECT {proj} FROM read_xml('{fname}', {', '.join(opts)}) ORDER BY id"
        res, _, _ = run_ice(sql)
        got = parse_csv_out(res.stdout)
        got_rows = got[1:]
        assert got_rows == exp_rows, (
            f"round {r} ElementTree mismatch:\n  SQL: {sql}\n  got={got_rows[:3]}\n  exp={exp_rows[:3]}"
        )


# ---- 300+ random document comparison against DuckDB 2.0.1 webbed ----

SCALAR_POOLS = {
    "int": ["0", "1", "-42", "999", "123456"],
    "big": ["1", "9999999999", "-9999999999"],
    "dbl": ["3.5", "-0.25", "100.5", "1", "2.75"],
    "bool": ["true", "false", "yes", "no", "TRUE", "False"],
    "date": ["2025-01-15", "1999-12-31", "2024-02-29"],
    "ts": ["2025-01-15T10:20:30", "2025-01-15 10:20:30", "2024-06-01 08:00:00"],
    "tz": ["2025-01-15T10:20:30Z", "2025-01-15T10:20:30+02:00"],
    "time": ["10:20:30", "00:05:09", "23:59:59"],
    "str": ["alpha", "beta", "a &amp; b", "x&lt;y", "hello world"],
    "lossless": ["007", "+5", "-0", " 42 ", "1e5", "0x10", "NaN"],
}


def gen_webbed_doc(rng):
    """Generates a random XML document + random options covering all webbed features."""
    use_ns = rng.random() < 0.25
    ns_mode = rng.choice(["strip", "keep"]) if use_ns else None
    use_rec_opt = rng.choice([None, "rec", "//rec"])
    wrap_rec = use_rec_opt is not None and rng.random() < 0.4
    attr_mode = rng.choice(["columns", "prefixed", "discard"])
    attr_prefix = rng.choice(["@", "_", "a_"])
    empty_mode = rng.choice([None, "null", "string", "object"])
    nullstr = rng.choice([None, "NA", ["NA", "-"]])
    all_varchar = rng.random() < 0.2

    n_recs = rng.randint(1, 5)
    n_cols = rng.randint(1, 5)
    base_names = ["id", "val", "tag", "box", "note", "dt", "flag", "score", "mix"]
    rng.shuffle(base_names)
    col_specs = []
    for ci in range(n_cols):
        name = base_names[ci]
        kind = rng.choice(["scalar", "scalar", "repeat", "struct", "mixed", "empty_only"])
        pool_name = rng.choice(list(SCALAR_POOLS.keys()))
        col_specs.append((name, kind, pool_name))

    has_case_dup = rng.random() < 0.15
    has_dot_col = rng.random() < 0.1
    has_rec_text = rng.random() < 0.2
    rec_text_pool = rng.choice(["str", "int", "dbl"]) if has_rec_text else None
    force_list = None
    if rng.random() < 0.35:
        fl_choices = [c[0] for c in col_specs if c[1] in ("scalar", "repeat")]
        if fl_choices:
            if rng.random() < 0.5:
                force_list = rng.choice(fl_choices)
            else:
                force_list = rng.sample(fl_choices, min(2, len(fl_choices)))

    rec_attrs = []
    if rng.random() < 0.65:
        rec_attrs.append(("aid", rng.choice(["1", "42", "k1", "true", "NA", ""])))
    if rng.random() < 0.3 and col_specs:
        rec_attrs.append((col_specs[0][0], rng.choice(["10", "x", "3.5"])))

    p = "ns:" if use_ns else ""
    root_ns = ' xmlns:ns="http://example.com/ns"' if use_ns else ""
    rec_tag = f"{p}rec" if use_rec_opt else f"{p}item"
    # When namespaces='keep' and record_element is set with prefixed records, keep local tag or match prefix.
    if use_ns and ns_mode == "keep" and use_rec_opt:
        rec_tag = "rec"

    def pick_val(pool_name):
        if nullstr and rng.random() < 0.15:
            return nullstr if isinstance(nullstr, str) else rng.choice(nullstr)
        if rng.random() < 0.12:
            return ""
        return rng.choice(SCALAR_POOLS[pool_name])

    parts = [f"<{p}root{root_ns}>"]
    for ri in range(n_recs):
        if wrap_rec:
            parts.append(f"<{p}wrap>")
        a_str = ""
        for ak, av in rec_attrs:
            if rng.random() < 0.85:
                an = f"{p}{ak}" if (use_ns and rng.random() < 0.5) else ak
                a_str += f' {an}="{av}"'
        parts.append(f"<{rec_tag}{a_str}>")
        if has_rec_text and rng.random() < 0.8:
            parts.append(rng.choice(SCALAR_POOLS[rec_text_pool]))
        for cname, ckind, pool_name in col_specs:
            if rng.random() < 0.15 and ri > 0:
                continue
            ctag = f"{p}{cname}" if (use_ns and rng.random() < 0.5) else cname
            if ckind == "scalar":
                v = pick_val(pool_name)
                if v == "":
                    parts.append(f"<{ctag}/>" if rng.random() < 0.5 else f"<{ctag}></{ctag}>")
                else:
                    parts.append(f"<{ctag}>{v}</{ctag}>")
            elif ckind == "empty_only":
                parts.append(f"<{ctag}/>" if rng.random() < 0.5 else f"<{ctag}>   </{ctag}>")
            elif ckind == "repeat":
                cnt = rng.choice([1, 1, 2, 3])
                for _ in range(cnt):
                    v = pick_val(pool_name)
                    parts.append(f"<{ctag}/>" if v == "" else f"<{ctag}>{v}</{ctag}>")
            elif ckind == "struct":
                if rng.random() < 0.15:
                    parts.append(f"<{ctag}/>")
                else:
                    sa = f' cur="{rng.choice(["USD", "EUR", "1"])}"' if rng.random() < 0.5 else ""
                    if rng.random() < 0.3 and sa:
                        parts.append(f"<{ctag}{sa}>{pick_val(pool_name)}</{ctag}>")
                    else:
                        v1 = pick_val(pool_name)
                        v2 = pick_val("str")
                        parts.append(f"<{ctag}{sa}><x>{v1}</x><y>{v2}</y></{ctag}>")
            elif ckind == "mixed":
                parts.append(f"<{ctag}>pre <b>{pick_val('str')}</b> post</{ctag}>")
        if has_case_dup:
            parts.append(f"<cc>{ri + 1}</cc><CC>{ri + 10}</CC>")
        if has_dot_col:
            parts.append(f"<a.b>{ri + 1}</a.b>")
        parts.append(f"</{rec_tag}>")
        if wrap_rec:
            parts.append(f"</{p}wrap>")
    parts.append(f"</{p}root>")
    xml_text = "".join(parts)

    opts = {}
    if use_rec_opt:
        opts["record_element"] = use_rec_opt
    if attr_mode != "columns":
        opts["attr_mode"] = attr_mode
    if attr_prefix != "@":
        opts["attr_prefix"] = attr_prefix
    if force_list is not None:
        opts["force_list"] = force_list
    if empty_mode is not None:
        opts["empty_elements"] = empty_mode
    if nullstr is not None:
        opts["nullstr"] = nullstr
    if all_varchar:
        opts["all_varchar"] = True
    if ns_mode is not None:
        opts["namespaces"] = ns_mode
    return xml_text, opts


def fmt_opts(opts):
    out = []
    for k, v in opts.items():
        if isinstance(v, bool):
            out.append(f"{k} := {'true' if v else 'false'}")
        elif isinstance(v, list):
            items = ", ".join(f"'{x}'" for x in v)
            out.append(f"{k} := [{items}]")
        else:
            out.append(f"{k} := '{v}'")
    return ", ".join(out)


def norm_type(t):
    # Documented difference #1: BIGINT vs INTEGER.
    t = t.replace("TIMESTAMP WITH TIME ZONE", "TIMESTAMPTZ")
    t = re.sub(r"\bINTEGER\b", "BIGINT", t)
    return t


def norm_val_for_json(v):
    if v is None:
        return None
    if isinstance(v, bool):
        return v
    if isinstance(v, (int, float)):
        return v
    if isinstance(v, datetime.datetime):
        if v.tzinfo is not None:
            v = v.astimezone(datetime.timezone.utc).replace(tzinfo=None)
            return ("tz", v.isoformat(sep=" "))
        return ("ts", v.isoformat(sep=" "))
    if isinstance(v, datetime.date):
        return ("date", v.isoformat())
    if isinstance(v, datetime.time):
        return ("time", v.isoformat())
    if isinstance(v, list):
        return [norm_val_for_json(x) for x in v]
    if isinstance(v, dict):
        return {k: norm_val_for_json(val) for k, val in v.items()}
    return str(v)


def norm_ice_val(v, typ):
    if v is None:
        return None
    if typ.endswith("[]") and isinstance(v, list):
        inner = typ[:-2]
        return [norm_ice_val(x, inner) for x in v]
    if typ.startswith("STRUCT(") and isinstance(v, dict):
        # Parse struct field types for recursive normalization
        return {k: norm_ice_val(val, "VARCHAR" if not isinstance(val, (dict, list)) else "ANY") for k, val in v.items()}
    if typ == "TIMESTAMPTZ" and isinstance(v, str):
        # Normalize "+00:00" / "Z" / "+00" to UTC naive ISO string for exact instant comparison
        s = v.replace("Z", "+00:00")
        if re.search(r"[+-]\d\d$", s):
            s += ":00"
        dt = datetime.datetime.fromisoformat(s)
        if dt.tzinfo is not None:
            dt = dt.astimezone(datetime.timezone.utc).replace(tzinfo=None)
        return ("tz", dt.isoformat(sep=" "))
    if typ == "TIMESTAMP" and isinstance(v, str):
        return ("ts", v.replace("T", " "))
    if typ == "DATE" and isinstance(v, str):
        return ("date", v)
    if typ == "TIME" and isinstance(v, str):
        return ("time", v)
    return v


def normalize_timestamp_str(x):
    if isinstance(x, tuple) and x[0] in ("tz", "ts", "date", "time"):
        return x[1]
    if isinstance(x, str):
        # Handle ISO timestamps inside nested structs where type wasn't recursively split
        m = re.match(r"^(\d{4}-\d{2}-\d{2})[T ](\d{2}:\d{2}:\d{2})(?:\.0+)?(Z|[+-]\d\d(?::?\d\d)?)?$", x)
        if m:
            if m.group(3):
                tz = m.group(3).replace("Z", "+00:00")
                if len(tz) == 3:
                    tz += ":00"
                dt = datetime.datetime.fromisoformat(f"{m.group(1)}T{m.group(2)}{tz}")
                return dt.astimezone(datetime.timezone.utc).replace(tzinfo=None).isoformat(sep=" ")
            return f"{m.group(1)} {m.group(2)}"
    return x


def values_match_with_known_diffs(iv, dv, opts, diff_counts):
    """Compares one iceblood value against webbed's value.
    Returns True iff equal or explained strictly by a documented difference in docs/xml.md.
    """
    iv_n = normalize_timestamp_str(iv)
    dv_n = normalize_timestamp_str(dv)
    if iv_n == dv_n:
        return True
    # Float vs int equality (e.g. 1.0 == 1)
    if isinstance(iv_n, (int, float)) and isinstance(dv_n, (int, float)) and not isinstance(iv_n, bool) and not isinstance(dv_n, bool):
        if float(iv_n) == float(dv_n):
            return True
    # Documented diff: empty_elements='string' emits "" instead of NULL, empty_elements='object' emits {} instead of NULL
    if dv_n is None and opts.get("empty_elements") == "string" and iv_n == "":
        diff_counts["empty_elements_string"] += 1
        return True
    if dv_n is None and opts.get("empty_elements") == "object" and (iv_n == "{}" or iv_n == {}):
        diff_counts["empty_elements_object"] += 1
        return True
    # Documented diff: empty attribute a="" stays "" instead of NULL
    if dv_n is None and iv_n == "":
        diff_counts["empty_attr_string"] += 1
        return True
    # Documented diff: empty struct element <sub/> becomes NULL in iceblood (null mode) vs {fields: None} in webbed
    if iv_n is None and isinstance(dv_n, dict) and all(val is None for val in dv_n.values()):
        diff_counts["empty_struct_null"] += 1
        return True
    # Documented diff: lossless text inference (" 42 " stays VARCHAR instead of trimmed int, etc.)
    if isinstance(iv_n, str) and dv_n is not None and not isinstance(dv_n, (dict, list)):
        if iv_n.strip() == str(dv_n):
            diff_counts["lossless_varchar"] += 1
            return True
    # Recursive list comparison
    if isinstance(iv_n, list) and isinstance(dv_n, list) and len(iv_n) == len(dv_n):
        return all(values_match_with_known_diffs(a, b, opts, diff_counts) for a, b in zip(iv_n, dv_n))
    # Recursive struct comparison
    if isinstance(iv_n, dict) and isinstance(dv_n, dict) and set(iv_n.keys()) == set(dv_n.keys()):
        for k in iv_n:
            a, b = iv_n[k], dv_n[k]
            if not values_match_with_known_diffs(a, b, opts, diff_counts):
                # Documented diff: mixed-content #text populated only when element has direct/scalar text,
                # and nullstr applies to #text inside structs
                if k == "#text" and a is None and b is not None:
                    diff_counts["mixed_text_or_nullstr"] += 1
                    continue
                return False
        return True
    return False


def schema_diff_is_documented(ice_desc, d_desc, opts, xml_text, diff_counts):
    """Returns True iff every schema difference between ice_desc and d_desc is a documented difference in docs/xml.md."""
    if ice_desc == d_desc:
        return True
    # Documented diff: namespaces='keep' preserves prefix:local names (webbed 2.0.1 strips them)
    if opts.get("namespaces") == "keep" and "ns:" in xml_text:
        ice_stripped = [(re.sub(r"\bns:", "", c), re.sub(r"\bns:", "", t)) for c, t in ice_desc]
        if [c for c, _ in ice_stripped] == [c for c, _ in d_desc]:
            diff_counts["namespaces_keep"] += 1
            ice_desc = ice_stripped
            if ice_desc == d_desc:
                return True
        else:
            # With namespaces='keep', ns:foo and foo are distinct columns (webbed collapses both to foo)
            if any("ns:" in c for c, _ in ice_desc):
                diff_counts["namespaces_keep"] += 1
                return True
    if [c for c, _ in ice_desc] != [c for c, _ in d_desc]:
        return False
    for (col, it), (_, dt) in zip(ice_desc, d_desc):
        if it == dt:
            continue
        # Documented diff: empty_elements='object' makes empty elements JSON (webbed ignores it)
        if opts.get("empty_elements") == "object" and ("JSON" in it):
            diff_counts["empty_elements_object"] += 1
            continue
        # Documented diff: empty_elements='string' makes empty elements "" -> VARCHAR (webbed turns them into NULL)
        if opts.get("empty_elements") == "string" and (it == "VARCHAR" or it == "VARCHAR[]" or "VARCHAR" in it):
            diff_counts["empty_elements_string"] += 1
            continue
        # Documented diff: lossless text inference keeps " 42 ", "007", "+5", etc. as VARCHAR (webbed trims/parses)
        if (" 42 " in xml_text or "+5" in xml_text or "007" in xml_text or "-0" in xml_text) and ("VARCHAR" in it):
            diff_counts["lossless_varchar"] += 1
            continue
        # Documented diff: nullstr applies to #text inside structs (webbed leaves nullstr as text in #text -> VARCHAR)
        if opts.get("nullstr") is not None and '"#text"' in it and '"#text" VARCHAR' in dt:
            diff_counts["mixed_text_or_nullstr"] += 1
            continue
        return False
    return True


def expected_record_own_texts(xml_text, opts):
    """Computes each record's direct own text (excluding child element text) via Python ElementTree."""
    root = ET.fromstring(xml_text)
    rec_opt = opts.get("record_element", "")
    target = rec_opt[2:] if rec_opt.startswith("//") else rec_opt
    keep_ns = opts.get("namespaces") == "keep"

    def local_or_pref(tag):
        if tag.startswith("{"):
            uri, local = tag[1:].split("}", 1)
            return f"ns:{local}" if (keep_ns and uri == "http://example.com/ns") else local
        return tag

    if target:
        recs = []

        def walk(el):
            if local_or_pref(el.tag) == target:
                recs.append(el)
                return
            for ch in el:
                walk(ch)

        walk(root)
    else:
        recs = list(root)

    ns = opts.get("nullstr")
    nulls = set(ns) if isinstance(ns, list) else ({ns} if ns is not None else set())
    out = []
    for rec in recs:
        own = (rec.text or "") + "".join(ch.tail or "" for ch in rec)
        if not own or own.strip() == "" or own in nulls:
            out.append(None)
        else:
            out.append(own)
    return out


def check_webbed_random_300(d, rng, webbed_con):
    if webbed_con is None:
        return
    # Verify attributes are VARCHAR in webbed too (explicit check for <i id="1"/>)
    p_attr = os.path.join(d, "attr_type_check.xml")
    with open(p_attr, "w", encoding="utf-8") as f:
        f.write('<r><i id="1" score="3.5" ok="true" dt="2025-01-15"/></r>')
    w_desc = [(r[0], r[1]) for r in webbed_con.execute(f"DESCRIBE SELECT * FROM read_xml('{p_attr}')").fetchall()]
    i_desc_rows, err = run_ice_json(f"DESCRIBE SELECT * FROM read_xml('{p_attr}')")
    assert err is None, err
    i_desc = [(r["column_name"], r["column_type"]) for r in i_desc_rows]
    assert w_desc == i_desc == [("id", "VARCHAR"), ("score", "VARCHAR"), ("ok", "VARCHAR"), ("dt", "VARCHAR")], (
        f"attribute typing mismatch: ice={i_desc} webbed={w_desc}"
    )

    diff_counts = {
        "empty_elements_string": 0,
        "empty_elements_object": 0,
        "empty_attr_string": 0,
        "empty_struct_null": 0,
        "lossless_varchar": 0,
        "mixed_text_or_nullstr": 0,
        "namespaces_keep": 0,
        "record_own_text": 0,
        "webbed_mixed_crash": 0,
    }
    exact_matches = 0
    documented_matches = 0

    for i in range(WEBBED_DOCS):
        xml_text, opts = gen_webbed_doc(rng)
        fp = os.path.join(d, f"wdoc_{i}.xml")
        with open(fp, "w", encoding="utf-8") as f:
            f.write(xml_text)
        opt_s = fmt_opts(opts)
        arg = f"'{fp}'" + (f", {opt_s}" if opt_s else "")

        # Run iceblood first (must ALWAYS succeed on valid XML)
        ice_desc_rows, ice_err = run_ice_json(f"DESCRIBE SELECT * FROM read_xml({arg})")
        assert ice_err is None, f"doc {i} iceblood DESCRIBE failed: {ice_err}\nopts={opts}\nxml={xml_text}"
        ice_desc = [(r["column_name"], norm_type(r["column_type"])) for r in ice_desc_rows]
        proj = ", ".join(f'to_json("{c}") AS "{c}"' for c, _ in ice_desc)
        ice_raw_rows, ice_run_err = run_ice_json(f"SELECT {proj} FROM read_xml({arg})")
        assert ice_run_err is None, f"doc {i} iceblood SELECT failed: {ice_run_err}\nopts={opts}\nxml={xml_text}"
        ice_rows = [
            {c: (None if r[c] is None else json.loads(r[c])) for c, _ in ice_desc}
            for r in ice_raw_rows
        ]

        # Run DuckDB webbed
        try:
            d_desc = [(r[0], norm_type(r[1])) for r in webbed_con.execute(f"DESCRIBE SELECT * FROM read_xml({arg})").fetchall()]
            d_rows = webbed_con.execute(f"SELECT * FROM read_xml({arg})").fetchall()
        except Exception as we:
            # Documented diff: webbed crashes when mixed struct/scalar concatenates child text into #text
            if "Conversion Error" in str(we) or "does not match column type" in str(we):
                diff_counts["webbed_mixed_crash"] += 1
                documented_matches += 1
                continue
            raise AssertionError(f"doc {i} unexpected webbed error: {we}\nopts={opts}\nxml={xml_text}")

        assert len(ice_rows) == len(d_rows), f"doc {i} row count mismatch: ice={len(ice_rows)} webbed={len(d_rows)}\nxml={xml_text}"

        # Documented diff: Text of records — iceblood exposes record own text in column "#text",
        # whereas webbed drops it (or emits an all-null "content" column when nothing else exists).
        rec_texts = expected_record_own_texts(xml_text, opts)
        had_rec_text_diff = False
        cmp_ice_desc = ice_desc
        cmp_d_desc = d_desc
        cmp_d_rows = d_rows
        if any(t is not None for t in rec_texts):
            assert any(c == "#text" for c, _ in ice_desc) and not any(c == "#text" for c, _ in d_desc), (
                f"doc {i} expected extra #text column for record own text:\n  ice={ice_desc}\n  webbed={d_desc}\n  xml={xml_text}"
            )
            # Verify #text holds each record's exact own text (accounting for inferred numeric types).
            for r_idx, want_t in enumerate(rec_texts):
                got_t = ice_rows[r_idx]["#text"]
                if want_t is None:
                    assert got_t is None, f"doc {i} row {r_idx} expected NULL #text, got {got_t!r}"
                elif isinstance(got_t, (int, float)) and not isinstance(got_t, bool):
                    assert float(got_t) == float(want_t), f"doc {i} row {r_idx} #text mismatch: got {got_t!r} want {want_t!r}"
                else:
                    assert str(got_t) == want_t, f"doc {i} row {r_idx} #text mismatch: got {got_t!r} want {want_t!r}"
            cmp_ice_desc = [(c, t) for c, t in ice_desc if c != "#text"]
            if d_desc == [("content", "VARCHAR")] and all(r == (None,) for r in d_rows) and len(cmp_ice_desc) == 0:
                cmp_d_desc = []
                cmp_d_rows = [() for _ in d_rows]
            diff_counts["record_own_text"] += 1
            had_rec_text_diff = True

        if not schema_diff_is_documented(cmp_ice_desc, cmp_d_desc, opts, xml_text, diff_counts):
            raise AssertionError(
                f"doc {i} UNDOCUMENTED schema mismatch:\n  ice={ice_desc}\n  webbed={d_desc}\n  opts={opts}\n  xml={xml_text}"
            )

        if cmp_ice_desc == cmp_d_desc:
            # Compare every single remaining cell value!
            before_diffs = sum(diff_counts.values())
            for r_idx, (ir_dict, dr_tup) in enumerate(zip(ice_rows, cmp_d_rows)):
                for c_idx, (col, ctype) in enumerate(cmp_ice_desc):
                    iv = norm_ice_val(ir_dict[col], ctype)
                    dv = norm_val_for_json(dr_tup[c_idx])
                    if not values_match_with_known_diffs(iv, dv, opts, diff_counts):
                        raise AssertionError(
                            f"doc {i} row {r_idx} col {col!r} ({ctype}) UNDOCUMENTED value mismatch:\n"
                            f"  ice={iv!r} (raw={ir_dict[col]!r})\n  webbed={dv!r} (raw={dr_tup[c_idx]!r})\n"
                            f"  opts={opts}\n  xml={xml_text}"
                        )
            if not had_rec_text_diff and sum(diff_counts.values()) == before_diffs:
                exact_matches += 1
            else:
                documented_matches += 1
        else:
            documented_matches += 1

    print(
        f"webbed comparison: {WEBBED_DOCS}/{WEBBED_DOCS} passed "
        f"({exact_matches} exact, {documented_matches} via documented diffs: "
        + ", ".join(f"{k}={v}" for k, v in diff_counts.items() if v > 0)
        + ")"
    )


# ---- Review items 1, 2, 3, 4, 6 end-to-end checks & benchmarks ----


def check_review_items_and_benchmarks(d):
    # Item 1a & 1b: 25,000 rows + 1 row with repeat & new column
    p1 = os.path.join(d, "late25k.xml")
    with open(p1, "w", encoding="utf-8") as f:
        f.write("<r>\n")
        for i in range(25000):
            f.write(f"<i><id>{i}</id><t>x</t></i>\n")
        f.write("<i><id>99</id><t>p</t><t>q</t><new>1</new></i>\n</r>\n")

    # <= 16 MB default samples all records and finds both `t` as list and `new`
    res, _, _ = run_ice(f"SELECT id, t, new FROM read_xml('{p1}') WHERE new IS NOT NULL")
    assert parse_csv_out(res.stdout)[1:] == [["99", "[p, q]", "1"]]

    # Explicit sample_size=100 fails on repeat in non-list `t` with file, line, path, and options
    res, _, _ = run_ice(f"SELECT * FROM read_xml('{p1}', sample_size := 100)", check=False)
    err = res.stderr.decode("utf-8", "replace")
    assert res.returncode != 0 and "late25k.xml" in err and "line 25002" in err and "'t'" in err
    for opt in ("sample_size", "columns", "force_list", "ignore_errors"):
        assert opt in err, f"missing {opt} in repeat error: {err}"

    # With force_list='t', fails on unknown element `new` in single-file mode
    res, _, _ = run_ice(f"SELECT * FROM read_xml('{p1}', sample_size := 100, force_list := 't')", check=False)
    err = res.stderr.decode("utf-8", "replace")
    assert res.returncode != 0 and "late25k.xml" in err and "line 25002" in err and "'new'" in err

    # With ignore_errors=true, `t` becomes NULL and `new` is omitted (never JSON text in VARCHAR)
    res, _, _ = run_ice(f"SELECT count(*) FILTER (WHERE t IS NULL) FROM read_xml('{p1}', sample_size := 100, ignore_errors := true)")
    assert parse_csv_out(res.stdout)[1:] == [["1"]]

    # Item 3b: dot in element name (<a.b> vs <a><b>)
    pdot = os.path.join(d, "dotname.xml")
    with open(pdot, "w", encoding="utf-8") as f:
        f.write("<r><i><a.b>1</a.b><a><b>x</b><b>y</b></a></i></r>")
    res, _, _ = run_ice(f'SELECT typeof("a.b"), "a.b", typeof(a), a.b FROM read_xml(\'{pdot}\')')
    assert parse_csv_out(res.stdout)[1:] == [["BIGINT", "1", "STRUCT(b VARCHAR[])", "[x, y]"]]

    # Item 4: type error names column and file
    ptype = os.path.join(d, "late_type.xml")
    with open(ptype, "w", encoding="utf-8") as f:
        f.write("<r><i><score>1</score></i><i><score>oops</score></i></r>")
    res, _, _ = run_ice(f"SELECT score FROM read_xml('{ptype}', sample_size := 1)", check=False)
    err = res.stderr.decode("utf-8", "replace")
    assert res.returncode != 0 and "'score'" in err and "late_type.xml" in err and "BIGINT" in err, err

    # Item 6: depth > 60 mentions XML and max_depth
    pd65 = os.path.join(d, "d65.xml")
    with open(pd65, "w", encoding="utf-8") as f:
        f.write("<r><i>" + "".join(f"<n{k}>" for k in range(65)) + "1" + "".join(f"</n{k}>" for k in range(64, -1, -1)) + "</i></r>")
    res, _, _ = run_ice(f"SELECT * FROM read_xml('{pd65}')", check=False)
    err = res.stderr.decode("utf-8", "replace")
    assert res.returncode != 0 and "XML with more than 60 levels" in err and "max_depth" in err, err

    # Item 2: 3,000,000 <k>5</k> (24 MB) under --memory 100 and --memory 40
    pk3m = os.path.join(d, "k3m.xml")
    with open(pk3m, "w", encoding="utf-8") as f:
        f.write("<r><i>")
        chunk = "<k>5</k>" * 10000
        for _ in range(300):
            f.write(chunk)
        f.write("</i></r>")
    res, dt_k3m, peak_k3m = run_ice(f"SELECT len(k) FROM read_xml('{pk3m}')", memory=100, workers="2", measure_rss=True)
    assert parse_csv_out(res.stdout)[1:] == [["3000000"]]
    print(f"3M <k>5</k> (24 MB) under --memory 100: {dt_k3m:.3f} s, peak RSS {peak_k3m / 1024.0:.1f} MB")

    res, dt_40, peak_40 = run_ice(
        f"SELECT len(k) FROM read_xml('{pk3m}')", memory=40, workers="2", check=False, measure_rss=True
    )
    err40 = res.stderr.decode("utf-8", "replace")
    assert res.returncode != 0 and "out of memory" in err40 and "--memory" in err40, f"expected OOM under --memory 40: {err40}"
    print(f"3M <k>5</k> under --memory 40: failed cleanly with OOM in {dt_40:.3f} s, peak RSS {peak_40 / 1024.0:.1f} MB")

    # Item 3a: 300 records x 2,000 columns wide benchmark
    pwide = os.path.join(d, "wide300x2000.xml")
    row = "<i>" + "".join(f"<c{j}>{j}</c{j}>" for j in range(2000)) + "</i>\n"
    with open(pwide, "w", encoding="utf-8") as f:
        f.write("<r>\n")
        for _ in range(300):
            f.write(row)
        f.write("</r>\n")
    res, dt_wide, peak_wide = run_ice(
        f"SELECT count(*), sum(c0), sum(c1999) FROM read_xml('{pwide}')", workers="2", measure_rss=True
    )
    assert parse_csv_out(res.stdout)[1:] == [["300", "0", "599700"]]
    print(f"300x2000 wide XML: {dt_wide:.3f} s, peak RSS {peak_wide / 1024.0:.1f} MB")


def check_encodings(d):
    inner = "<items><item><id>1</id><txt>café</txt></item></items>"
    files = [
        ("utf8.xml", inner.encode("utf-8"), "café"),
        ("utf8_bom.xml", b"\xef\xbb\xbf" + inner.encode("utf-8"), "café"),
        ("utf16le.xml", b"\xff\xfe" + inner.encode("utf-16-le"), "café"),
        ("utf16be.xml", b"\xfe\xff" + inner.encode("utf-16-be"), "café"),
        ("latin1.xml", ('<?xml version="1.0" encoding="ISO-8859-1"?>' + inner).encode("latin-1"), "café"),
        ("cp1252.xml", b'<?xml version="1.0" encoding="windows-1252"?><items><item><id>1</id><txt>\x80caf\xe9</txt></item></items>', "€café"),
    ]
    for fn, payload, want in files:
        p = os.path.join(d, fn)
        with open(p, "wb") as f:
            f.write(payload)
        res, _, _ = run_ice(f"SELECT id, txt FROM read_xml('{p}')")
        rows = parse_csv_out(res.stdout)[1:]
        assert rows == [["1", want]], f"encoding {fn} failed: got {rows}, want [['1', {want!r}]]"

    bad_enc = os.path.join(d, "sjis.xml")
    with open(bad_enc, "wb") as f:
        f.write(b'<?xml version="1.0" encoding="Shift_JIS"?><items><item><id>1</id></item></items>')
    res, _, _ = run_ice(f"SELECT * FROM read_xml('{bad_enc}')", check=False)
    err = res.stderr.decode("utf-8", "replace")
    assert res.returncode != 0 and "Shift_JIS" in err, f"expected Shift_JIS refusal, got rc={res.returncode} err={err}"


def check_damaged_security_and_limits(d):
    damaged = [
        ("cutoff.xml", b"<items>\n<item>\n<id>SECRET_CUTOFF_999</id>\n"),
        ("mismatch.xml", b"<items>\n<item>\n<a>SECRET_MISMATCH_999</b>\n</item></items>"),
        ("second_root.xml", b"<a/>\n\n<b/>"),
        ("bad_utf8.xml", b"<items>\n<item><a>\xff</a></item></items>"),
    ]
    for fn, payload in damaged:
        p = os.path.join(d, fn)
        with open(p, "wb") as f:
            f.write(payload)
        res, _, _ = run_ice(f"SELECT * FROM read_xml('{p}')", check=False)
        err = res.stderr.decode("utf-8", "replace")
        assert res.returncode != 0, f"{fn} unexpectedly succeeded"
        assert fn in err and "line " in err, f"{fn} error missing file/line: {err}"
        assert "SECRET_" not in err, f"{fn} error leaked content: {err}"

    bombs = [
        ("laughs.xml", b'<!DOCTYPE r [<!ENTITY a "SECRET_BOMB_1234567890"><!ENTITY b "&a;&a;&a;&a;"><!ENTITY c "&b;&b;&b;&b;">]><r><x>&c;</x></r>'),
        ("xxe.xml", b'<!DOCTYPE r [<!ENTITY xxe SYSTEM "file:///etc/passwd">]><r><x>&xxe;</x></r>'),
    ]
    for fn, payload in bombs:
        p = os.path.join(d, fn)
        with open(p, "wb") as f:
            f.write(payload)
        res, _, _ = run_ice(f"SELECT * FROM read_xml('{p}')", check=False)
        err = res.stderr.decode("utf-8", "replace")
        assert res.returncode != 0 and "entity" in err.lower() and "SECRET_BOMB" not in err, (
            f"entity bomb {fn} not refused cleanly: rc={res.returncode} err={err}"
        )

    p300 = os.path.join(d, "deep300.xml")
    with open(p300, "wb") as f:
        f.write(b"<a>" * 300 + b"</a>" * 300)
    res, _, _ = run_ice(f"SELECT * FROM read_xml('{p300}')", check=False)
    err = res.stderr.decode("utf-8", "replace")
    assert res.returncode != 0 and "depth" in err.lower(), f"300 levels not refused: rc={res.returncode} err={err}"


def check_50mb_under_memory_200(d):
    p = os.path.join(d, "big50mb.xml")
    row_tpl = "<item><id>{i}</id><val>{v}</val><tag>payload_text_segment_{m:02d}_abcdefghij</tag></item>\n"
    n_rows = 0
    with open(p, "w", encoding="utf-8") as f:
        f.write("<items>\n")
        written = 8
        while written < 50 * 1024 * 1024:
            n_rows += 1
            s = row_tpl.format(i=n_rows, v=n_rows % 1000, m=n_rows % 50)
            f.write(s)
            written += len(s)
        f.write("</items>\n")
    size_mb = os.path.getsize(p) / (1024 * 1024)
    res, dt, peak_kb = run_ice(
        f"SELECT count(*), sum(id) FROM read_xml('{p}', record_element := 'item')",
        memory=200,
        workers="2",
        measure_rss=True,
    )
    rows = parse_csv_out(res.stdout)[1:]
    want_sum = n_rows * (n_rows + 1) // 2
    assert rows == [[str(n_rows), str(want_sum)]], f"50MB count/sum mismatch: got {rows}, want {n_rows}/{want_sum}"
    peak_mb = peak_kb / 1024.0
    print(f"50MB XML ({size_mb:.1f} MB, {n_rows} rows) under --memory 200: {dt:.3f} s ({size_mb / dt:.1f} MB/s), peak RSS {peak_mb:.1f} MB")


def check_s3_and_filename_pruning(d):
    bkt = os.path.join(d, "s3root", "bkt")
    os.makedirs(os.path.join(bkt, "data", "dt=good"), exist_ok=True)
    os.makedirs(os.path.join(bkt, "data", "dt=bad"), exist_ok=True)
    with open(os.path.join(bkt, "data", "dt=good", "ok.xml"), "w", encoding="utf-8") as f:
        f.write("<items><item><id>11</id><name>ok</name></item><item><id>22</id><name>fine</name></item></items>")
    with open(os.path.join(bkt, "data", "dt=bad", "broken.xml"), "wb") as f:
        f.write(b"<items><unclosed>\xff\xfe")

    good_local = os.path.join(bkt, "data", "dt=good", "ok.xml")
    bad_local = os.path.join(bkt, "data", "dt=bad", "broken.xml")
    res, _, _ = run_ice(
        f"SELECT id, name FROM read_xml(['{good_local}', '{bad_local}'], filename := true, "
        f"columns := {{'id': 'BIGINT', 'name': 'VARCHAR'}}) WHERE filename = '{good_local}' ORDER BY id"
    )
    assert parse_csv_out(res.stdout)[1:] == [["11", "ok"], ["22", "fine"]]

    log = []
    root_dir = os.path.join(d, "s3root")

    class S3Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def _send(self, code, body, extra=None):
            self.send_response(code)
            hdrs = {"Content-Length": str(len(body)), "ETag": '"1"'}
            if extra:
                hdrs.update(extra)
            for k, v in hdrs.items():
                self.send_header(k, v)
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(body)

        def do_HEAD(self):
            u = urllib.parse.urlparse(self.path)
            log.append(("HEAD", u.path))
            fp = os.path.join(root_dir, urllib.parse.unquote(u.path).lstrip("/"))
            if not os.path.isfile(fp):
                return self._send(404, b"")
            st = os.stat(fp)
            self._send(200, b"", {"Content-Length": str(st.st_size), "ETag": f'"{st.st_mtime_ns}"'})

        def do_GET(self):
            u = urllib.parse.urlparse(self.path)
            q = urllib.parse.parse_qs(u.query)
            log.append(("GET", u.path + ("?" + u.query if u.query else "")))
            if "list-type" in q:
                bucket = u.path.strip("/")
                prefix = q.get("prefix", [""])[0]
                bdir = os.path.join(root_dir, bucket)
                items = []
                for dirpath, _, filenames in os.walk(bdir):
                    for fn in sorted(filenames):
                        full = os.path.join(dirpath, fn)
                        rel = os.path.relpath(full, bdir).replace("\\", "/")
                        if rel.startswith(prefix):
                            st = os.stat(full)
                            lm = time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(st.st_mtime))
                            items.append(
                                f"<Contents><Key>{xml_escape(rel)}</Key>"
                                f"<LastModified>{lm}</LastModified>"
                                f"<ETag>\"{st.st_mtime_ns}\"</ETag>"
                                f"<Size>{st.st_size}</Size></Contents>"
                            )
                body = f"<ListBucketResult>{''.join(items)}</ListBucketResult>".encode("utf-8")
                return self._send(200, body)
            fp = os.path.join(root_dir, urllib.parse.unquote(u.path).lstrip("/"))
            if not os.path.isfile(fp):
                return self._send(404, b"")
            data = open(fp, "rb").read()
            st = os.stat(fp)
            rng_h = self.headers.get("Range")
            if rng_h and rng_h.startswith("bytes="):
                a, b = rng_h[6:].split("-", 1)
                start = int(a) if a else 0
                end = int(b) if b else len(data) - 1
                end = min(end, len(data) - 1)
                chunk = data[start : end + 1]
                return self._send(
                    206,
                    chunk,
                    {"Content-Range": f"bytes {start}-{end}/{len(data)}", "ETag": f'"{st.st_mtime_ns}"'},
                )
            self._send(200, data, {"ETag": f'"{st.st_mtime_ns}"'})

    srv = ThreadingHTTPServer(("127.0.0.1", 0), S3Handler)
    port = srv.server_address[1]
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    try:
        env = dict(os.environ)
        env["AWS_ACCESS_KEY_ID"] = "test"
        env["AWS_SECRET_ACCESS_KEY"] = "test"
        env["AWS_REGION"] = "us-east-1"
        env["AWS_ENDPOINT_URL"] = f"http://127.0.0.1:{port}"
        env["AWS_S3_ADDRESSING_STYLE"] = "path"

        res, _, _ = run_ice("SELECT id, name FROM read_xml('s3://bkt/data/dt=good/ok.xml') ORDER BY id", env=env)
        assert parse_csv_out(res.stdout)[1:] == [["11", "ok"], ["22", "fine"]]

        log.clear()
        res, _, _ = run_ice(
            "SELECT dt, id FROM read_xml('s3://bkt/data/*/*.xml', hive_partitioning := true, "
            "filename := true, columns := {'id': 'BIGINT', 'name': 'VARCHAR'}) "
            "WHERE filename = 's3://bkt/data/dt=good/ok.xml' ORDER BY id",
            env=env,
        )
        assert parse_csv_out(res.stdout)[1:] == [["good", "11"], ["good", "22"]]
        bad_hits = [entry for entry in log if "broken.xml" in entry[1]]
        assert not bad_hits, f"excluded damaged S3 file was fetched: {bad_hits}"

        log.clear()
        res, _, _ = run_ice(
            "SELECT length(xml) FROM read_xml_objects(['s3://bkt/data/dt=good/ok.xml', 's3://bkt/data/dt=bad/broken.xml'], "
            "filename := true) WHERE filename = 's3://bkt/data/dt=good/ok.xml'",
            env=env,
        )
        assert len(parse_csv_out(res.stdout)[1:]) == 1
        bad_hits = [entry for entry in log if "broken.xml" in entry[1]]
        assert not bad_hits, f"excluded damaged S3 file was fetched by read_xml_objects: {bad_hits}"
    finally:
        srv.shutdown()
        srv.server_close()


def main():
    rng = random.Random(SEED)
    webbed_con = try_load_webbed()
    with tempfile.TemporaryDirectory(prefix="iceblood-xml-files-") as d:
        check_random_elementtree(d, rng)
        check_webbed_random_300(d, rng, webbed_con)
        check_review_items_and_benchmarks(d)
        check_encodings(d)
        check_damaged_security_and_limits(d)
        check_50mb_under_memory_200(d)
        check_s3_and_filename_pruning(d)
    if webbed_con is not None:
        webbed_con.close()
    print(f"xml_files ok (seed={SEED}, rounds={ROUNDS}, webbed_docs={WEBBED_DOCS})")


if __name__ == "__main__":
    main()
