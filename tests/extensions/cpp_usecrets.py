"""Verify extension-owned temporary secrets through SQL and package callbacks."""

from pathlib import Path
import shutil
import sys
import tempfile

from check import cli
from check_cpp import build, package
from host_query import script


def explicit_providers(binary, bridge, fixture):
    run = cli(binary, f"{bridge}={fixture}")
    keys = "key_id 'synthetic', secret 'synthetic'"
    native = f"create secret native_gcs (type gcs, provider config, {keys}, scope 'gs://bucket/'); "
    named = native.replace("native_gcs", "addon").replace("provider config", "provider 'CPPSecrets.Config'")
    query = "select name from which_secret('gs://bucket/path', 'gcs')"
    catalog = "select provider, secret_string from duckdb_secrets()"
    result = run(named + catalog, [("cppsecrets.config", "name=addon;type=gcs;provider=cppsecrets.config;"
                                    "serializable=false;scope=gs://bucket/;key_id=redacted;secret=redacted")])
    if "credential_chain" not in result.stderr or "managed_identity" not in result.stderr:
        raise AssertionError(f"missing discovery warnings\n{result.stderr}")
    for sql in (native + named, named + native):
        run(sql + query, [("native_gcs",)])
    run(native + named.replace("bucket/", "bucket/p") + query, [("addon",)])
    run(named + "drop secret addon; " + query, [])
    # Two workers provide the same type and provider. Only one gets the
    # values, and a worker with just this registration must still load.
    with tempfile.TemporaryDirectory() as tmp:
        second = Path(tmp) / "cppconfig.duckdb_extension"
        shutil.copyfile(fixture, second)
        both = cli(binary, f"{bridge}={fixture}", f"{bridge}={second}")
        both(named.replace("CPPSecrets", "cppconfig") + query, [("addon",)])
        both(named.replace("CPPSecrets", "missing"), error="TYPE and PROVIDER")
    cases = [
        ("aws", "config", keys), ("s3", "config", keys), ("r2", "config", keys),
        ("iceberg", "config", "token 'synthetic'"),
        ("azure", "config", "connection_string 'synthetic'"),
        ("azure", "access_token", "access_token 'synthetic'"),
        ("azure", "service_principal", "tenant_id 'synthetic', client_id 'synthetic', client_secret 'synthetic'"),
    ]
    sql = "".join(f"create secret ext{i} (type {kind}, provider 'cppsecrets.{provider}', {values}); "
                  for i, (kind, provider, values) in enumerate(cases))
    run(sql + "select type, provider from duckdb_secrets() order by name",
        [(kind, f"cppsecrets.{provider}") for kind, provider, _ in cases])
    run(named.replace(keys, "key_id 'synthetic'"), error="requires explicit credentials")
    run(named.replace(keys, "key_id 'synthetic', secret getenv('FIXTURE_ONLY')"), error="requires explicit credentials")
    run(named.replace(keys, "provider config, " + keys), error="duplicate TYPE or PROVIDER")
    run(named.replace("type gcs", "type iceberg").replace("CPPSecrets", "missing"), error="TYPE and PROVIDER")
    run("set enable_external_access=false; " + named, error="enable_external_access is false")
    run("create secret (type gcs, provider 'cppsecrets.credential_chain', chain 'none')",
        error="credential discovery by extensions is unavailable")
    run("create secret (type azure, provider 'cppsecrets.managed_identity', client_id 'synthetic')",
        error="credential discovery by extensions is unavailable")


def checks(binary, bridge, fixture):
    explicit_providers(binary, bridge, fixture)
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
    options = ("create secret nested (type demo, provider collections, passwords ['it''s,synthetic','NULL',''], "
               "metadata_parameters map {'K':'x=y','k':'café'}, scope ['demo://a','demo://b']); ")
    run(options + "select secret_string from duckdb_secrets()",
        [("name=nested;type=demo;provider=collections;serializable=false;scope=demo://a,demo://b;"
          "metadata_parameters=redacted;passwords=redacted",)])
    run("create secret empty_options (type demo, provider collections, passwords [], metadata_parameters map {}); "
        "select name from duckdb_secrets()", [("empty_options",)])
    for bad in [options.replace("nested", "duplicate_options").replace("'k':'café'", "'K':'café'"),
                options.replace("['it''s,synthetic','NULL','']", "'synthetic'"),
                options.replace("map {'K':'x=y','k':'café'}", "['synthetic']")]:
        rejected = run(bad, error="secret operation failed")
        if "synthetic" in rejected.stdout + rejected.stderr:
            raise AssertionError("collection diagnostic exposed secret contents")


if __name__ == "__main__":
    if len(sys.argv) == 4:
        checks(*sys.argv[1:])
    else:
        with tempfile.TemporaryDirectory() as tmp:
            fixture = Path(tmp) / "cppsecrets.duckdb_extension"
            build(fixture, "cpp_usecrets_fixture.cpp")
            package(fixture)
            checks(*sys.argv[1:], fixture)
