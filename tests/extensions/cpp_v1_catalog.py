"""Exercise C v1 registration through the 2.0.1 C++ worker catalog."""

import os
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from unittest.mock import patch

from check import cli
from check_cpp import build, package


def checks(binary, worker, adapter, include):
    with TemporaryDirectory() as tmp:
        path = Path(tmp) / "semantic_views.duckdb_extension"
        plugin = f"{worker}=capi:{adapter}={path}"
        # An incompatible release must fail before mapping the package.
        for version, release in (("v1.5.6", "v0.22.3"), ("v1.5.5", "v0.22.2")):
            package(path, version=version, abi="C_STRUCT", release=release)
            cli(binary, plugin)("select 1", error="unsupported semantic_views catalog ABI")
            path.unlink()

        build(path, "cpp_v1_catalog.cpp", ("-I", include))
        package(path, version="v1.5.6", abi="C_STRUCT", release="v0.22.2")
        cli(binary, f"{adapter}={path}")("select 1", error="needs the C++ catalog worker")
        run = cli(binary, plugin, lifecycle=("cpp",))
        run("select v1_catalog_shift(n) from v1_catalog", [(42,)])
        run("select extension_name from duckdb_functions() where function_name='v1_catalog_shift'",
            [("semantic_views",)])
        with patch.dict(os.environ, ICEBLOOD_TEST_V1_REGISTRATION="fail"):
            run("select 1", error="rejected after catalog registration")
        with patch.dict(os.environ, ICEBLOOD_TEST_V1_REGISTRATION="empty"):
            run("select 1", error="registered no supported functions")


if __name__ == "__main__":
    checks(sys.argv[1], *(Path(p).resolve() for p in sys.argv[2:]))
