"""Verify extension-owned temporary secrets through SQL and package callbacks."""

from pathlib import Path
import sys
import tempfile

from check import cli
from check_cpp import build, package
from host_query import script


def checks(binary, bridge, fixture):
    run = cli(binary, f"{bridge}={fixture}")
    base = "create secret (type demo, token 'synthetic', port 4111); "
    deep = "create secret deep (type DEMO, provider fixture, token 'synthetic', port 4111, scope 'demo://a'); "
    query = "select name from which_secret('demo://a/x', 'Demo')"
    run(base + deep + "create secret verify (type demo, token 'synthetic', port 4111); " + query, [("deep",)])
    run(deep.replace("DEMO", "gcs") + "select name from which_secret('alias', 'gcs')", [("deep",)])
    run("create secret builtin_gcs (type gcs, provider config, key_id 'synthetic', secret 'synthetic'); "
        "select name from duckdb_secrets()", [("builtin_gcs",)])
    run(base + deep + "select name from which_secret('alias', 'demo')", [("deep",)])
    run(base + deep + "drop secret DEEP; " + query, [("__default_demo",)])
    run(deep + "drop secret deep; " + deep + query, [("deep",)])
    run(base + deep + deep.replace("create", "create or replace").replace("demo://a", "demo://b") + query,
        [("__default_demo",)])
    run(deep + deep.replace("secret deep", "secret if not exists deep").replace("4111", "42") + query,
        [("deep",)])
    run(deep + "select name, type, provider, persistent, storage, secret_string from duckdb_secrets()",
        [("deep", "demo", "fixture", False, "memory",
          "name=deep;type=demo;provider=fixture;serializable=false;scope=demo://a;port=redacted;token=redacted")])
    # Stay in a single worker through errors. A rejected CREATE must
    # leave its name free and a rejected REPLACE must preserve the object.
    create = deep.rstrip("; ")
    bad = create.replace("demo://a", "bad-utf8")
    replace = bad.replace("create", "create or replace")
    probe = query.replace("select name", "select name as id")
    result = script(binary, f"{bridge}={fixture}", [
        bad, create, probe, replace, probe,
        replace.replace("bad-utf8", "bad-field"), probe,
        replace.replace("bad-utf8", "bad-list"), probe,
        replace.replace("bad-utf8", "bad-size"), probe,
        "drop secret deep", create, probe,
    ], [("deep",)] * 6, error="extension secret operation failed")
    if result.stderr.count("extension secret operation failed") != 5:
        raise AssertionError(result.stderr)
    run(deep + deep, error="already")
    run(deep.replace("port", "unknown"), error="secret operation failed")
    run(deep.replace("fixture", "missing"), error="TYPE and PROVIDER")
    run("set enable_external_access = false; " + deep, error="enable_external_access is false")
    rejected = run(deep.replace("synthetic", "sensitive-sentinel"), error="secret operation failed")
    if "sensitive-sentinel" in rejected.stdout + rejected.stderr:
        raise AssertionError("provider diagnostic exposed an option value")
    run("select count(*) from duckdb_secrets()", [(0,)])


if __name__ == "__main__":
    if len(sys.argv) == 4:
        checks(*sys.argv[1:])
    else:
        with tempfile.TemporaryDirectory() as tmp:
            fixture = Path(tmp) / "cppsecrets.duckdb_extension"
            build(fixture, "cpp_usecrets_fixture.cpp")
            package(fixture)
            checks(*sys.argv[1:], fixture)
