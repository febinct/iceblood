"""Test trusted, unmodified python_udf and quackformers binaries offline."""

import argparse
import os
from pathlib import Path
import tempfile
from unittest.mock import patch

from check import cli


def python_checks(binary, cpp, v1, package, libpython):
    isolated = f"{cpp}=capi:{v1}={package}"
    direct = f"{v1}={package}"
    run = cli(binary, isolated)
    with patch.dict(os.environ):
        os.environ.pop("PYUD_PYTHON_LIB", None)
        os.environ.pop("PYUD_VENV", None)
        run("select 1", error="python_udf requires PYUD_PYTHON_LIB")
        os.environ["PYUD_PYTHON_LIB"] = libpython.name
        run("select 1", error="absolute path")
        os.environ["PYUD_PYTHON_LIB"] = str(v1)
        run("select 1", error="lacks the CPython API")
        os.environ["PYUD_PYTHON_LIB"] = str(libpython)
        cli(binary, isolated + ";" + str(package))("select 1", error="requires a standalone package")
        for plugin in (direct, isolated):
            run = cli(binary, plugin)
            run("select py_eval('int(x)+2', v) as n from (values (1,'40'), (2,'5'), (3, null)) t(i,v) order by i",
                [("42",), ("7",), (None,)])
            run("select py_eval('x.upper()', 'café') as upper_text, py_eval('__import__(''math'').isqrt(int(x))', '81') as root",
                [("CAFÉ", "9")])
            run("select * from py_script('result = [(1,2), (3,4)]')", [(1, 2), (3, 4)])
    print("ok python_udf direct and isolated", flush=True)


def model_checks(binary, cpp, v1, package):
    run = cli(binary, f"{cpp}=capi:{v1}={package}")
    with tempfile.TemporaryDirectory() as cache, patch.dict(os.environ):
        os.environ.pop("BERT_MODEL_FOLDER", None)
        os.environ.pop("JINA_MODEL_FOLDER", None)
        run("select 1", error="quackformers requires BERT_MODEL_FOLDER")
        os.environ["BERT_MODEL_FOLDER"] = "https://example.invalid/model"
        run("select 1", error="absolute local directory")
        for key in ("BERT_MODEL_FOLDER", "JINA_MODEL_FOLDER"):
            root = Path(cache).resolve() / key
            root.mkdir()
            os.environ[key] = str(root)
            run("select 1", error=f"{key}/tokenizer.json")
            (root / "tokenizer.json").write_text("{}")
            (root / "model.safetensors").touch()
            run("select 1", error=f"{key}/model.safetensors")
            (root / "model.safetensors").write_bytes(b"corrupt")
        # Malformed nonempty inputs panic in the signed 1.5.6 build.
        # cli() requires a normal error exit, never a signal in Iceblood.
        cli(binary, f"{v1}={package}")("select 1", error="requires worker isolation")
        run("select 1", error="worker terminated by signal")
    print("ok quackformers offline preflight and worker isolation", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    for name in ("cpp", "v1", "python_udf", "libpython", "quackformers"):
        parser.add_argument(name, type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    python_checks(args.iceblood, args.cpp, args.v1, args.python_udf, args.libpython)
    model_checks(args.iceblood, args.cpp, args.v1, args.quackformers)
