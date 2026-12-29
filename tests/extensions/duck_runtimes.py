"""Test trusted, unmodified python_udf and quackformers binaries offline."""

import argparse
import json
import os
from pathlib import Path
import tempfile
from unittest.mock import patch

from check import cli
from host_query import script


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
            weights = root / "model.safetensors"
            for invalid in (b"version https://git-lfs.github.com/spec/v1", b"corrupt",
                            (2**64 - 1).to_bytes(8, "little") + b"{}", (2).to_bytes(8, "little") + b"{}"):
                weights.write_bytes(invalid)
                run("select 1", error=f"invalid safetensors header or missing weights in {key}/model.safetensors")
            # Valid envelope, invalid tokenizer. The worker still has to
            # contain failures that only the package decoder can detect.
            weights.write_bytes((2).to_bytes(8, "little") + b"{}x")
        # Malformed nonempty inputs panic in the signed 1.5.6 build.
        # cli() requires a normal error exit, never a signal in Iceblood.
        cli(binary, f"{v1}={package}")("select 1", error="requires worker isolation")
        run("select 1", error="worker terminated by signal")
    print("ok quackformers offline preflight and worker isolation", flush=True)


def catalog_checks(binary, cpp, v1, package):
    plugin = f"{cpp}=capi:{v1}={package}"
    run = cli(binary, plugin)
    run("select count(*) from semantic_layer._definitions", [(0,)])
    run("select * from verify_semantic_view_yaml('sales','{}')", error="missing field `dimensions`")
    run("select function_type, extension_name from duckdb_functions() where function_name='list_semantic_views'",
        [("table", "semantic_views")])
    run("select * from show_semantic_metrics('missing')", error="does not exist")
    run("select * from list_semantic_views('unsupplied')", error="positional")
    run("select * from list_semantic_views()", [])
    run("select count(*) from show_semantic_metrics_all()", [(0,)])

    # A persisted definition in the format of the signed package. Leave
    # output_type absent on base columns to exercise live schema binding.
    data = {
        "created_on": "2026-04-03", "database_name": "memory", "schema_name": "main",
        "comment": "Sales by city", "tables": [{"alias": "o", "table": "orders", "pk_columns": ["id"]}],
        "dimensions": [{"name": "city", "expr": "o.region", "source_table": "o", "is_filter": True}],
        "facts": [{"name": "payment", "expr": "o.amount", "source_table": "o", "access": "Private"}],
        "metrics": [
            {"name": "total", "expr": "sum(o.amount)", "source_table": "o", "synonyms": ["Gross", "Sum"]},
            {"name": "by_city", "expr": "sum(total) over (partition by city)", "source_table": "o",
             "output_type": "HUGEINT", "window_spec": {"window_function": "sum", "inner_metric": "total",
                                                      "partition_dims": ["city"]}},
        ],
        "materializations": [{"name": "daily", "table": "summary", "dimensions": ["city"], "metrics": ["total"]}],
    }
    add = "insert into semantic_layer._definitions values "
    script(binary, plugin, [
        "create table orders(id integer, region varchar, amount integer)",
        add + f"('main','sales','{json.dumps(data)}')",
        "select name as id, created_on, kind, database_name, schema_name, comment from list_semantic_views()",
        "select name as id, table_name, synonyms from show_semantic_metrics_all() where name='total'",
        "select name as id, data_type, labels from show_semantic_dimensions_all()",
        "select name as id, data_type from show_semantic_facts('main.sales')",
        "create schema other", "create table other.orders(amount varchar)", "use other",
        "select name as id, data_type from show_semantic_facts('main.sales')", "use main",
        "select name as id, required from show_semantic_dimensions_for_metric('sales','by_city')",
        "select column_name as id, kind from show_columns_in_semantic_view('SALES') order by 1",
        "select object_name as id, property_value from describe_semantic_view('sales') "
        "where property='ACCESS_MODIFIER' and object_kind='FACT'",
        "select name as id, metrics from show_semantic_materializations_all()",
        "select name as id from show_semantic_dimensions('sales')",
        "select name as id from show_semantic_facts_all()",
        "select name as id from show_semantic_materializations('sales')",
        "begin", add + """('other','sales','{"dimensions":[],"metrics":[{"name":"net","expr":"1"}]}')""",
        "select name as id from show_semantic_metrics('sales', search_path := ['other'])",
        "select count(*) as id from list_terse_semantic_views()", "rollback",
        "select count(*) as id from list_terse_semantic_views()",
        "begin", "delete from semantic_layer._definitions", "select count(*) as id from show_semantic_metrics_all()",
        "rollback", "select count(*) as id from show_semantic_metrics_all()",
    ], [
        ("sales", "2026-04-03", "SEMANTIC_VIEW", "memory", "main", "Sales by city"),
        ("total", "o", '["Gross","Sum"]'), ("city", "VARCHAR", '["FILTER"]'), ("payment", "INTEGER"), ("payment", "INTEGER"),
        ("city", True), ("by_city", "METRIC"), ("city", "DIMENSION"), ("total", "METRIC"),
        ("payment", "PRIVATE"), ("daily", '["total"]'), ("city",), ("payment",), ("daily",), ("net",), (2,), (1,), (0,), (2,),
    ])
    script(binary, plugin, [
        add + "('main','invalid','{}')", "select name as id, comment from list_semantic_views()",
        "select count(*) as id from show_semantic_metrics_all()", "select * from describe_semantic_view('invalid')",
    ], [("invalid", ""), (0,)], error="missing field `dimensions`")
    for invalid in (7, None):
        document = json.dumps({"dimensions": [], "metrics": [{"name": "y", "expr": "1", "access": invalid}]})
        run(add + f"('main','sales','{document}'); select * from show_columns_in_semantic_view('sales')",
            error="invalid access modifier")
    run("attach ':memory:' as aux; use aux; attach ':memory:' as semantic_layer; use iceberg; "
        "select * from list_semantic_views()", error="shadows the semantic_layer schema")
    print("ok semantic_views catalog, YAML validation, inspection and rollback", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    for name in ("cpp", "v1", "python_udf", "libpython", "quackformers"):
        parser.add_argument(name, type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("--semantic-views", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    python_checks(args.iceblood, args.cpp, args.v1, args.python_udf, args.libpython)
    model_checks(args.iceblood, args.cpp, args.v1, args.quackformers)
    if args.semantic_views:
        catalog_checks(args.iceblood, args.cpp, args.v1, args.semantic_views)
