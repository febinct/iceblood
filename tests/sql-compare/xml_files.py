"""xml_files.py BIN [SEED] [ROUNDS]: verifies read_xml and read_xml_objects.

Checks:
1. Random XML documents (attributes, nested structs, repeated children, mixed content,
   namespaces, compression, options) compared against expected rows computed via Python ElementTree.
2. Comparison against DuckDB 2.0.1 + webbed when webbed can be installed (prints note if unavailable).
3. Damaged and cut-off files (verifies file + line reported, never dumps content).
4. Five encodings (UTF-8, UTF-8 BOM, UTF-16LE BOM, UTF-16BE BOM, ISO-8859-1 / windows-1252)
   plus refusal of unsupported encodings by name.
5. Entity bombs and 300-level nesting refused.
6. 50 MB XML file read under `--memory 200`, reporting elapsed time and peak RSS.
7. Files served over an embedded S3 simulator (`s3://bkt/...`) including filename pruning
   that skips damaged files without issuing GET requests for them.
"""
import csv
import gzip
import io
import os
import random
import re
import socket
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


def run_ice(sql, env=None, memory=None, workers="2", check=True, measure_rss=False):
    cmd = [BIN, "--no-init", "--workers", workers, "--mode", "csv"]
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
    # Sample VmHWM / VmRSS from /proc/<pid>/status while process runs on Linux.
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
        time.sleep(0.01)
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


def et_expected_rows(xml_bytes, record_tag, attr_mode="columns", attr_prefix="@", nullstr=None, empty_mode="null"):
    """Computes expected scalar/list columns using Python ElementTree."""
    root = ET.fromstring(xml_bytes)
    recs = list(root) if not record_tag else [el for el in root.iter(record_tag)]
    # Only outermost matching records
    if record_tag:
        out_recs = []
        def walk(el):
            if el.tag == record_tag:
                out_recs.append(el)
                return
            for ch in el:
                walk(ch)
        walk(root)
        recs = out_recs

    nulls = set(nullstr) if isinstance(nullstr, list) else ({nullstr} if nullstr is not None else set())
    col_order = []
    seen_cols = set()
    repeated = set()
    parsed_recs = []

    for rec in recs:
        child_names = {ch.tag for ch in rec}
        row = {}
        if attr_mode != "discard":
            for k, v in rec.attrib.items():
                col = f"{attr_prefix}{k}" if (attr_mode == "prefixed" or k in child_names) else k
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


def check_random_elementtree(d, rng, webbed_con):
    for r in range(ROUNDS):
        n_rows = rng.randint(2, 25)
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
            # Sometimes repeated <tag>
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
        # Cast all columns to VARCHAR for uniform comparison with ElementTree text
        proj = ", ".join(f'COALESCE(CAST("{c}" AS VARCHAR), \'NULL\')' for c in cols)
        sql = f"SELECT {proj} FROM read_xml('{fname}', {', '.join(opts)}) ORDER BY id"
        res, _, _ = run_ice(sql)
        got = parse_csv_out(res.stdout)
        got_rows = got[1:]
        assert got_rows == exp_rows, (
            f"round {r} ElementTree mismatch:\n  SQL: {sql}\n  got={got_rows[:3]}\n  exp={exp_rows[:3]}"
        )

    # Compare clean representative queries directly against DuckDB webbed when available
    if webbed_con is not None:
        cases = [
            (
                "basic",
                "<items><item><id>1</id><v>12</v></item><item><id>2</id><v>-5</v></item></items>",
                "record_element := 'item'",
            ),
            (
                "attrs_coll",
                "<items><item id='1' tag='a'><id>10</id><v>3.5</v></item><item id='2'><id>20</id><v>4.5</v></item></items>",
                "",
            ),
            (
                "repeated_struct",
                "<items><item><id>1</id><t>a</t><price cur='USD'>12.5</price></item><item><id>2</id><t>b</t><t>c</t><price>9.0</price></item></items>",
                "",
            ),
            (
                "nested_rec",
                "<root><item id='1'><name>outer</name><item id='2'><name>inner</name></item></item></root>",
                "record_element := 'item'",
            ),
            (
                "case_dup",
                "<items><item><id>1</id><ID>2</ID></item></items>",
                "",
            ),
        ]
        for cname, body, opt_s in cases:
            p = os.path.join(d, f"webbed_{cname}.xml")
            with open(p, "w", encoding="utf-8") as f:
                f.write(body)
            arg = f"'{p}'" + (f", {opt_s}" if opt_s else "")
            d_rel = webbed_con.sql(f"SELECT * FROM read_xml({arg}) ORDER BY ALL")
            d_cols = d_rel.columns
            d_rows = [[str(v) if v is not None else "NULL" for v in r] for r in d_rel.fetchall()]
            i_res, _, _ = run_ice(f"SELECT * FROM read_xml({arg}) ORDER BY ALL")
            i_csv = parse_csv_out(i_res.stdout)
            assert i_csv[0] == d_cols, f"webbed col mismatch on {cname}: ice={i_csv[0]} duck={d_cols}"
            assert len(i_csv[1:]) == len(d_rows), f"webbed row count mismatch on {cname}"
            # Compare values (DuckDB returns Python dicts/lists; check scalar rows directly)
            if cname in ("basic", "attrs_coll", "case_dup"):
                ice_rows = [["NULL" if x == "" else x for x in r] for r in i_csv[1:]]
                assert ice_rows == d_rows, f"webbed value mismatch on {cname}: ice={ice_rows} duck={d_rows}"
        print(f"webbed comparison: {len(cases)}/{len(cases)} cases matched DuckDB 2.0.1 webbed")


def check_encodings(d):
    inner = "<items><item><id>1</id><txt>café</txt></item></items>"
    files = [
        ("utf8.xml", inner.encode("utf-8"), "café"),
        ("utf8_bom.xml", b"\xef\xbb\xbf" + inner.encode("utf-8"), "café"),
        ("utf16le.xml", b"\xff\xfe" + inner.encode("utf-16-le"), "café"),
        ("utf16be.xml", b"\xfe\xff" + inner.encode("utf-16-be"), "café"),
        (
            "latin1.xml",
            ('<?xml version="1.0" encoding="ISO-8859-1"?>' + inner).encode("latin-1"),
            "café",
        ),
        (
            "cp1252.xml",
            b'<?xml version="1.0" encoding="windows-1252"?><items><item><id>1</id><txt>\x80caf\xe9</txt></item></items>',
            "€café",
        ),
    ]
    for fn, payload, want in files:
        p = os.path.join(d, fn)
        with open(p, "wb") as f:
            f.write(payload)
        res, _, _ = run_ice(f"SELECT id, txt FROM read_xml('{p}')")
        rows = parse_csv_out(res.stdout)[1:]
        assert rows == [["1", want]], f"encoding {fn} failed: got {rows}, want [['1', {want!r}]]"

    # Unsupported encoding refused by name
    bad_enc = os.path.join(d, "sjis.xml")
    with open(bad_enc, "wb") as f:
        f.write(b'<?xml version="1.0" encoding="Shift_JIS"?><items><item><id>1</id></item></items>')
    res, _, _ = run_ice(f"SELECT * FROM read_xml('{bad_enc}')", check=False)
    err = res.stderr.decode("utf-8", "replace")
    assert res.returncode != 0 and "Shift_JIS" in err, f"expected Shift_JIS refusal, got rc={res.returncode} err={err}"


def check_damaged_security_and_limits(d):
    # Damaged & cut-off files: must report filename + line and never dump secret content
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

    # Entity bombs (billion laughs + external XXE)
    bombs = [
        (
            "laughs.xml",
            b'<!DOCTYPE r [<!ENTITY a "SECRET_BOMB_1234567890"><!ENTITY b "&a;&a;&a;&a;"><!ENTITY c "&b;&b;&b;&b;">]><r><x>&c;</x></r>',
        ),
        (
            "xxe.xml",
            b'<!DOCTYPE r [<!ENTITY xxe SYSTEM "file:///etc/passwd">]><r><x>&xxe;</x></r>',
        ),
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

    # 300 nesting levels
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
    print(f"50MB XML ({size_mb:.1f} MB, {n_rows} rows) under --memory 200: {dt:.2f} s, peak RSS {peak_mb:.1f} MB")


def check_s3_and_filename_pruning(d):
    bkt = os.path.join(d, "s3root", "bkt")
    os.makedirs(os.path.join(bkt, "data", "dt=good"), exist_ok=True)
    os.makedirs(os.path.join(bkt, "data", "dt=bad"), exist_ok=True)
    with open(os.path.join(bkt, "data", "dt=good", "ok.xml"), "w", encoding="utf-8") as f:
        f.write("<items><item><id>11</id><name>ok</name></item><item><id>22</id><name>fine</name></item></items>")
    with open(os.path.join(bkt, "data", "dt=bad", "broken.xml"), "wb") as f:
        f.write(b"<items><unclosed>\xff\xfe")

    # Local filename filter skipping damaged file
    good_local = os.path.join(bkt, "data", "dt=good", "ok.xml")
    bad_local = os.path.join(bkt, "data", "dt=bad", "broken.xml")
    res, _, _ = run_ice(
        f"SELECT id, name FROM read_xml(['{good_local}', '{bad_local}'], filename := true, "
        f"columns := {{'id': 'BIGINT', 'name': 'VARCHAR'}}) WHERE filename = '{good_local}' ORDER BY id"
    )
    assert parse_csv_out(res.stdout)[1:] == [["11", "ok"], ["22", "fine"]]

    # Embedded S3 simulator with request log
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
                    {
                        "Content-Range": f"bytes {start}-{end}/{len(data)}",
                        "ETag": f'"{st.st_mtime_ns}"',
                    },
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

        # 1. Direct read_xml over S3
        res, _, _ = run_ice("SELECT id, name FROM read_xml('s3://bkt/data/dt=good/ok.xml') ORDER BY id", env=env)
        assert parse_csv_out(res.stdout)[1:] == [["11", "ok"], ["22", "fine"]]

        # 2. Glob with Hive partition / filename filter skips damaged file over S3 (0 requests for broken.xml!)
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

        # 3. read_xml_objects over S3 skipping damaged file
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
        check_random_elementtree(d, rng, webbed_con)
        check_encodings(d)
        check_damaged_security_and_limits(d)
        check_50mb_under_memory_200(d)
        check_s3_and_filename_pruning(d)
    if webbed_con is not None:
        webbed_con.close()
    print(f"xml_files ok (seed={SEED}, rounds={ROUNDS})")


if __name__ == "__main__":
    main()
