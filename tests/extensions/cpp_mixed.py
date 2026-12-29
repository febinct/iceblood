"""Exercise a C++ package with C v2 dependencies in one worker."""

import os
from pathlib import Path
import tempfile
from unittest.mock import patch

from check import cli
from duck_copy import queries as copy_queries
from duck_config import settings as config_settings


def checks(binary, bridge, parent, adapter, fixtures):
    def package(name):
        path = fixtures / (name + ".duckdb_extension")
        return f"{bridge}=capi:{adapter}={path};{parent}"

    factory = fixtures / "duck_factory.duckdb_extension"
    cli(binary, f"{bridge}=capi:{adapter}={factory}")("select factory_checked()", [(True,)])
    cli(binary, package("duck_factory"))("select 1", error="private DuckDB factory operations are unavailable")

    config = fixtures / "duck_config.duckdb_extension"
    config_settings(cli(binary, f"{bridge}=capi:{adapter}={config}"))

    # A C dependency can register only SQL macros. Its initializer needs
    # the same host as the C++ parent, including extraction during load.
    with patch.dict(os.environ, ICEBLOOD_TEST_MACRO_ONLY="1"):
        cli(binary, package("duck_config"), lifecycle=("cpp",))(
            "select duck_answer(), cpp_shift(40)", [(42, 42)])

    run = cli(binary, package("duck_callbacks"), lifecycle=("callbacks", "cpp"))
    run("pragma callback_answer(42)", [(42,)])
    run("select distinct extension_name from duckdb_functions() where function_name='callback_total'",
        [("duck_callbacks",)])
    run("pragma cpp_start; pragma cpp_query(39)", [(42,)])
    # The parent registers nested shapes. Both C resolvers must see the
    # correct prefix, even when no ANY argument supplies a concrete type.
    run("select typeof(callback_missing()) as t, callback_missing() is null as missing, "
        "callback_identity([cpp_shift(i), null])[1] as x from range(3) t(i) order by i",
        [("BIGINT[]", True, n) for n in (2, 3, 4)])
    run("select callback_total(cpp_shift(i)) as n from range(3) t(i)", [(27,)])

    # Run both directions through the worker, including multi-batch and
    # empty inputs, typed options, bind/flush/read failures and cleanup.
    plugin = package("duck_copy")
    run = cli(binary, plugin, lifecycle=("checkcopy", "cpp"))
    with tempfile.TemporaryDirectory(dir=fixtures) as folder:
        copy_queries(run, Path(folder), (binary, plugin))


def mixed_checks(binary, bridge, adapter, fixtures):
    from check_cpp import build, package

    parent = fixtures / "cppfixture.duckdb_extension"
    build(parent)
    package(parent)
    checks(binary, bridge, parent, adapter, fixtures)
