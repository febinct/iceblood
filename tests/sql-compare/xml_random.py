"""Random XML documents: nothing that Python's parser finds in a record may be missing from what read_xml returns, nor be there twice.

    python3 tests/sql-compare/xml_random.py ICEBLOOD [SEED] [ROUNDS]

With all_varchar the texts themselves are compared, record by record, otherwise only how many there are.
"""
import json
import os
import random
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ElementTree
from xml.sax.saxutils import escape, quoteattr

VALUES = ["1", "2.5", "x", "007", " 5 ", "true", "2024-01-02", "a<b&c", "é😀", "q\"'", "-3", "1e5", "99999999999999999999", "0.10", "2024-01-02 03:04:05", "12:00", "NaN", "\\", "a\tb", "}{[]", "null"]
NAMES = ["a", "b", "c", "a.b", "a-b", "_x", "B", "é", "id"]
CASE_ONLY = "fields that differ only in their case"


def element(r, name, depth):
    attributes = "".join(f" {n}={quoteattr(r.choice(VALUES))}" for n in r.sample(["k", "m", "a", "a.b"], r.choice([0, 0, 0, 1, 2])))
    if depth and r.random() < 0.4: inner = "".join(element(r, r.choice(NAMES), depth - 1) for _ in range(r.randint(0, 4)))
    else:
        text = r.choice(VALUES)
        inner = r.choice(["", escape(text), escape(text), f"<![CDATA[{text}]]>", f"{escape(text)}<!-- c -->"])
    if r.random() < 0.05 and "<" in inner: inner = "mix" + inner
    return f"<{name}{attributes}>{inner}</{name}>" if inner or r.random() < 0.5 else f"<{name}{attributes}/>"


def texts_in(e, is_record=False):
    """The texts of an element. That of a mixed one has those of its children in it too, except for a record's."""
    out = list(e.attrib.values())
    own = (e.text or "") + "".join(c.tail or "" for c in e)
    if len(e) == 0: return out + [own]
    if own.strip(): out.append(own if is_record else "".join(e.itertext()))
    for c in e: out += texts_in(c)
    return out


def texts_of(value):
    if isinstance(value, dict): return [t for v in value.values() for t in texts_of(v)]
    if isinstance(value, list): return [t for v in value for t in texts_of(v)]
    if isinstance(value, str) and value[:1] in ("{", "[") and value not in VALUES:
        try: return texts_of(json.loads(value))
        except ValueError: pass
    return [] if value is None else [str(value)]


def main():
    program = sys.argv[1]
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 300
    same = refused = bad = 0
    with tempfile.TemporaryDirectory() as d:
        path, out = os.path.join(d, "t.xml"), os.path.join(d, "t.json")
        for k in range(seed, seed + rounds):
            r = random.Random(k)
            document = "<r>" + r.choice(["", "\n"]) + "\n".join(element(r, "i", r.randint(0, 3)) for _ in range(r.randint(1, 5))) + "</r>"
            typed = r.random() < 0.4
            with open(path, "w", encoding="utf-8") as f: f.write(document)
            p = subprocess.run([program, "--no-init", f"COPY (FROM read_xml('{path}'{'' if typed else ', all_varchar = true'})) TO '{out}' (FORMAT json)"], capture_output=True, text=True, timeout=60)
            if p.returncode and CASE_ONLY in p.stderr:
                refused += 1
                continue
            want = [sorted(t for t in texts_in(i, True) if t) for i in ElementTree.fromstring(document)]
            got = p.stderr
            if p.returncode == 0:
                with open(out, encoding="utf-8") as f: got = [sorted(t for t in texts_of(json.loads(line)) if t) for line in f]
                if typed: want, got = [len(x) for x in want], [len(x) for x in got]
            if want == got: same += 1
            else:
                bad += 1
                print(f"FAIL seed {k}: {document}\n  Python   {want}\n  iceblood {got}")
    print(f"{same} the same, {refused} with names that differ only in case, {bad} differ")
    sys.exit(1 if bad else 0)


main()
