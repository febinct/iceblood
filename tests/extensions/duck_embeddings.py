"""Run signed quackformers offline with BERT_MODEL_FOLDER and JINA_MODEL_FOLDER.

Use the MiniLM and Jina snapshots pinned by quackformers 11d5856. To compare
every coordinate, pass the matching DuckDB 1.5.6 Python to --reference and
an offline --extension-directory. Only the reference process imports DuckDB.
"""

import argparse
import json
import math
import os
from pathlib import Path
import subprocess
import sys


SQL = """select i, embed(s) as bert, embed_jina(s) as jina
         from (values (1,'I prefer tea.'), (2,null), (3,'Café au lait'),
                      (4,''), (5,'I prefer tea.')) t(i,s) order by i"""


def configure():
    for key in ("BERT_MODEL_FOLDER", "JINA_MODEL_FOLDER"):
        folder = Path(os.environ.get(key, ""))
        if not folder.is_absolute() or not all((folder / f).is_file() for f in ("tokenizer.json", "model.safetensors")):
            raise SystemExit(f"set {key} to an absolute directory with the local tokenizer and weights")

    os.environ.setdefault("RAYON_NUM_THREADS", "2")


def reference(package, directory):
    import duckdb

    with duckdb.connect(config={"extension_directory": directory, "threads": 1,
                                "autoinstall_known_extensions": False, "autoload_known_extensions": False}) as db:
        db.execute("load '" + package.replace("'", "''") + "'")
        print(json.dumps(db.execute(SQL).fetchall()))


def check(rows, expected):
    if [row[0] for row in rows] != [1, 2, 3, 4, 5]:
        raise AssertionError("missing or reordered embedding results")
    if expected is not None and [row[0] for row in expected] != [1, 2, 3, 4, 5]:
        raise AssertionError("missing or reordered reference results")
    for column, (name, size) in enumerate((("bert", 384), ("jina", 768)), 1):
        for i, row in enumerate(rows):
            vector = row[column]
            if i == 1:
                if vector is not None or (expected and expected[i][column] is not None):
                    raise AssertionError(f"{name} did not preserve NULL")
                continue
            if len(vector) != size or not math.isclose(math.hypot(*vector), 1, abs_tol=1e-5):
                raise AssertionError(f"{name} row {i+1} is not a normalized {size}-vector")
            if expected:
                for j, (actual, want) in enumerate(zip(vector, expected[i][column], strict=True)):
                    if not math.isclose(actual, want, abs_tol=1e-6):
                        raise AssertionError(f"{name} row {i+1} component {j}: {actual} != {want}")
        if rows[0][column] != rows[4][column] or rows[0][column] == rows[2][column]:
            raise AssertionError(f"{name} returned inconsistent embeddings")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    for name in ("cpp", "v1", "package"):
        parser.add_argument(name, type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("--reference")
    parser.add_argument("--extension-directory")
    args = parser.parse_args()
    if bool(args.reference) != bool(args.extension_directory):
        parser.error("supply --reference and --extension-directory together")

    configure()
    plugin = f"{args.cpp}=capi:{args.v1}={args.package}"
    cmd = [args.iceblood, "--no-init", "--workers", "1", "--mode", "json", "--extension", plugin, SQL]
    data = json.loads(subprocess.check_output(cmd, timeout=90))
    rows = []
    for row in data:
        # Iceblood's JSON mode renders LIST columns as text.
        vectors = [row["bert"], row["jina"]]
        rows.append([row["i"], *(json.loads(v) if isinstance(v, str) else v for v in vectors)])
    expected = None
    if args.reference:
        cmd = [args.reference, "-B", __file__, "--emit-reference", args.package, args.extension_directory]
        expected = json.loads(subprocess.check_output(cmd, timeout=90))
    check(rows, expected)
    print("ok quackformers MiniLM and Jina" + (" with reference" if expected else ""))


if __name__ == "__main__":
    if sys.argv[1:2] == ["--emit-reference"]:
        configure()
        reference(*sys.argv[2:])
    else:
        main()
