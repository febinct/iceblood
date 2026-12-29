"""Verify extension-owned secrets through SQL and package callbacks."""

import os
from pathlib import Path
import shutil
import sys
import tempfile
from unittest.mock import patch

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
    web = ("create secret web in connection (type lower('HTTP'), "
           "scope ['https://a.example', 'https://b.example']); ")
    run(named + web + "select name, storage from which_secret('https://B.example:443/x', 'http')",
        [("web", "connection")])
    run(named + web + "select name from which_secret('https://a.example.other/x', 'http')", [])
    run(named + "create secret web in connection (type http, scope [])", error="nonempty list for SCOPE")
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


PROVIDERS = "ICEBLOOD_EXTENSION_CREDENTIAL_PROVIDERS"
STORES = "ICEBLOOD_EXTENSION_SECRET_STORES"


def permissions(run):
    chain = "create secret c (type gcs, provider 'cppsecrets.credential_chain', chain 'synthetic'); "
    identity = "create secret m (type azure, provider 'cppsecrets.managed_identity'); "
    catalog = "select name, provider, secret_string from duckdb_secrets() order by name"
    custom = "create secret custom in vault (type demo, provider 'cppsecrets.stored', scope 'demo://a'); "
    query = "select name, persistent, storage from which_secret('demo://a/x', 'demo')"
    run(custom, error="host permission")
    with patch.dict(os.environ, {PROVIDERS: "other.credential_chain", STORES: "other.vault"}):
        run(chain, error="credential discovery")
        run(custom, error="host permission")
    with patch.dict(os.environ, {PROVIDERS: "cppsecrets.credential_chain"}):
        run(identity, error="credential discovery")
        run(custom, error="host permission")
        run("set enable_external_access=false; " + chain, error="enable_external_access is false")
        rejected = run(chain.replace("synthetic", "invalid"), error="secret operation failed")
        if "chain-sensitive-sentinel" in rejected.stdout + rejected.stderr:
            raise AssertionError("credential provider error escaped")
    with patch.dict(os.environ, {PROVIDERS: "CPPSecrets.credential_chain,cppsecrets.managed_identity"}):
        run(chain + identity + catalog, [
            ("c", "cppsecrets.credential_chain", "name=c;type=gcs;provider=cppsecrets.credential_chain;"
             "serializable=false;scope=synthetic://;chain=redacted"),
            ("m", "cppsecrets.managed_identity", "name=m;type=azure;provider=cppsecrets.managed_identity;"
             "serializable=false;scope=synthetic://"),
        ])
    with patch.dict(os.environ, {STORES: "cppsecrets.vault,cppsecrets.hidden,cppsecrets.durable"}):
        run(chain, error="credential discovery")
        run(custom.replace("cppsecrets.", ""), error="qualified provider")
        run(custom.replace("in vault", "in missing"), error="host permission")
        run(custom.replace("in vault", "in hidden") + query, [])
        run(custom + query.replace("demo://a/x", "custom-match"), [("custom", "TEMPORARY", "vault")])
        memory = "create secret base (type demo, token 'synthetic', port 4111, scope 'demo://a'); "
        inspect = "create secret inspect (type demo, provider 'cppsecrets.stored', scope 'elsewhere'); "
        run(memory + custom + inspect + query, [("custom", "TEMPORARY", "vault")])
        run(custom + custom.replace("create", "create or replace").replace("demo://a", "demo://b") + query, [])
        run(custom + custom.replace("create", "create or replace").replace("in vault", "in hidden"),
            error="before changing storage")
        run(custom + "drop secret custom from hidden", error="no secret")
        run(custom + "set enable_external_access=false; drop secret custom", error="enable_external_access is false")
        run(custom + "drop secret custom from vault; " + custom + query, [("custom", "TEMPORARY", "vault")])
        rejected = run(custom.replace("secret custom", "secret reject"), error="secret operation failed")
        if "storage-sensitive-sentinel" in rejected.stdout + rejected.stderr:
            raise AssertionError("storage error escaped")
        durable = custom.replace("in vault", "in durable")
        run(durable, error="secret operation failed")
        run(custom.replace("create secret", "create persistent secret"), error="secret operation failed")
        durable = durable.replace("create secret", "create persistent secret")
        run(durable + "select name, persistent, storage from duckdb_secrets()", [("custom", True, "durable")])
        run(durable + query, [("custom", "PERSISTENT", "durable")])
        run(durable + "drop secret custom; " + query, [])


def reopened_store(run):
    catalog = "select name, persistent, storage, secret_string from duckdb_secrets() order by name"
    query = "select name, persistent, storage from which_secret('existing://once', 'demo')"
    create = "create persistent secret seed in archive (type demo, provider 'cppsecrets.stored', scope 'fresh://'); "
    run(catalog, [])
    with patch.dict(os.environ, {STORES: "unrelated.archive,cppsecrets.vault"}):
        run(catalog, [])
    with patch.dict(os.environ, {STORES: "cppsecrets.archive"}):
        run(catalog, [
            ("old", True, "archive", "name=old;type=demo;provider=cppsecrets.stored;serializable=false;scope=old://"),
            ("seed", True, "archive", "name=seed;type=demo;provider=cppsecrets.stored;serializable=false;scope=existing://"),
        ])
        run(query, [("seed", "PERSISTENT", "archive")])
        run(query.replace("once", "tie"), [("old", "PERSISTENT", "archive")])
        run(create, error="already")
        run(create.replace("secret seed", "secret if not exists seed") + query, [("seed", "PERSISTENT", "archive")])
        replace = create.replace("create", "create or replace")
        run(replace + query, [])
        run(replace + query.replace("existing://", "fresh://"), [("seed", "PERSISTENT", "archive")])
        run("drop secret SEED from archive; " + query, [])
        run("drop secret seed; select name from duckdb_secrets()", [("rotated",)])
        run("drop secret seed; drop secret rotated; select name from duckdb_secrets()", [])
        run("set enable_external_access=false; " + catalog, error="enable_external_access is false")


def checks(binary, bridge, fixture):
    with patch.dict(os.environ, {PROVIDERS: "", STORES: ""}):
        permissions(cli(binary, f"{bridge}={fixture}"))
        reopened_store(cli(binary, f"{bridge}={fixture}"))
        default_checks(binary, bridge, fixture)


def default_checks(binary, bridge, fixture):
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


def fixtures(directory):
    directory = Path(directory)
    raw = directory / "cppsecrets.so"
    build(raw, "cpp_usecrets_fixture.cpp")
    paths = []
    for patch_level in (0, 1):
        fixture = directory / str(patch_level) / "cppsecrets.duckdb_extension"
        fixture.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(raw, fixture)
        package(fixture, version=f"v2.0.{patch_level}")
        paths.append(fixture)
    return paths


if __name__ == "__main__":
    if len(sys.argv) > 3:
        for path in sys.argv[3:]:
            checks(*sys.argv[1:3], path)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            for path in fixtures(tmp):
                checks(*sys.argv[1:], path)
