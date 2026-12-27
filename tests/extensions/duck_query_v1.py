"""Iceblood queries and writes through the stable DuckDB C API."""

from pathlib import Path
import tempfile

from check import build, cli
from host_query import script


def queries(binary, bridge, path):
    plugin = f"{bridge}={path}"
    run = cli(binary, plugin, lifecycle=("v1 SQL",))
    run("select registered_twice(21)", [(42,)])
    run("select stable_query_total('copied database')", error="original opaque get_database handle")
    for control in ("begin", "commit", "rollback"):
        run(f"select stable_query_total('{control}')", error="nested SQL cannot control the transaction")
    script(binary, plugin, [
        "create temp table source_rows as select i::bigint as n from range(4101) t(i)",
        "select stable_query_total('select nullif(n, 2048) as n from source_rows') as id, "
        "stable_query_total('select n from source_rows where n < 0') as empty",
    ], [(sum(range(4101)) - 2048, 0)])
    run("select stable_query_total(q) from (values (1, 'select 43::bigint as n'), "
        "(2, 'select -9::bigint as n'), (3, null)) t(i, q) order by i", [(43,), (-9,), (None,)])
    run("select stable_query_total('select query_missing_column')", error="there is no column query_missing_column")
    script(binary, plugin, [
        "select i as id, label from v1_writes order by i",
        "begin",
        "select stable_query_total('update v1_writes set i = i + 1 where i = 7; "
        "delete from v1_writes where i = 8') as id",
        "select stable_query_total('select i::bigint as n from v1_writes') as id",
        "rollback",
        "select stable_query_total('insert into v1_writes values (2, null); select i::bigint as n from v1_writes') as id",
        "select count(*) as id from v1_writes",
    ], [(3, "quoted ';? --"), (5, None), (7, ";?"), (7, ";?"), (11, "from appender"), (2,), (19,), (35,), (6,)])
    run("select stable_query_total('select stable_query_total(null::varchar) as n')",
        error="there is no function stable_query_total")
    script(binary, plugin, [
        "select current_setting('stable_limit') as id, stable_limit_plus_width(1::float) as f, "
        "stable_limit_plus_width(1::double) as d",
        "set global stable_limit = 20",
        "set session stable_limit = 10",
        "select stable_limit_plus_width(1::float) as id",
        "reset session stable_limit",
        "select stable_limit_plus_width(1::float) as id",
        "reset global stable_limit",
        "select current_setting('stable_limit') as id",
    ], [(7, 11, 15), (14,), (24,), (7,)])
    run("set stable_limit = 'bad'", error="invalid value for DuckDB setting")
    script(binary, plugin, [
        "set global stable.csv_limit = 31",
        'set session "Stable"."CSV_Limit" = 14',
        "select current_setting('STABLE.csv_limit') as id, current_setting('stable_limit') as plain",
        "reset session stable.csv_limit",
        "select current_setting('stable.csv_limit') as id",
        'reset global "stable.csv_limit"',
        "select current_setting('stable.csv_limit') as id, len(aliases) as alias_count "
        "from duckdb_settings() where name='stable.csv_limit'",
    ], [(14, 7), (31,), (7, 0)])
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        macros = Path(tmp) / "duck_macros_v1.duckdb_extension"
        macros.hardlink_to(path)
        macro_plugin = f"{bridge}={macros}"
        cli(binary, macro_plugin)("select v1_total([10, null, 30]) as n, v1_total([4, 5], 1) as m", [(42, 10)])
        copied = Path(tmp) / "duck_copied_v1.duckdb_extension"
        copied.hardlink_to(path)
        cli(binary, f"{bridge}={copied}")("select 1", error="original opaque get_database handle")
        for name in ("duck_noop_v1", "duck_rollback_v1"):
            rejected = Path(tmp) / (name + ".duckdb_extension")
            rejected.hardlink_to(path)
            cli(binary, macro_plugin, f"{bridge}={rejected}")("select 1", error="registered no supported functions")
    print("ok DuckDB C v1 nested SQL", flush=True)


def checks(binary, bridge, include, folder, platform):
    from check_v1 import package

    path = folder / "duck_query_v1.duckdb_extension"
    build("duck_query_v1.c", include, path)
    package(path, platform, "v1.5.6")
    queries(binary, bridge, path)

    alias = folder / "duck_alias_v1.duckdb_extension"
    build("duck_alias_v1.c", include, alias)
    package(alias, platform, "v1.5.6")
    aliases(binary, bridge, path, alias)


def aliases(binary, bridge, path, alias):
    install_only = alias.with_name("duck_install_v1.duckdb_extension")
    install_only.hardlink_to(alias)
    prefix = f"{bridge}=adapter:{bridge}={path};"
    cli(binary, prefix + str(alias), lifecycle=("v1 SQL",))(
        "select stable_query_total('select 42::bigint as n')", [(42,)])
    cli(binary, prefix + str(install_only), lifecycle=("v1 SQL",))(
        "select 1", error="expected a DuckDB alias")
    cli(binary, f"{bridge}={alias}")("select 1", error="alias dependency unavailable")
    cli(binary, prefix + str(path))("select 1", error="duplicate DuckDB alias")
    cli(binary, f"{bridge}=adapter:implicit.so={path};{alias}")("select 1", error="expected adapter:")
    print("ok DuckDB C v1 local alias", flush=True)
