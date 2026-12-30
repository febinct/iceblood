"""Check dqtest's signed binder, initialization and session persistence."""

import argparse
from pathlib import Path

from check import cli
from host_query import script


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    success = "SUCCESS: DQ tables initialized"
    tables = ("select count(*) as id from information_schema.tables "
              "where table_name in ('dq_tests', 'dq_test_results')")
    script(binary, plugin, [
        "describe select * from dq_init()", tables,
        "select count(*) as id from dq_init()", tables,
        "insert into dq_tests(test_name, table_name, test_type, tags) values "
        "('sku_key', 'products', 'unique', ['key']), ('stock', 'products', 'range', null)",
        "select status as id from dq_init()",
        "select count(distinct test_id) as id, min(length(test_id)) as width, min(severity) as severity, "
        "count(*) filter (where enabled and created_at is not null and updated_at is not null) as ready, "
        "max(tags[1]) as tag from dq_tests",
        "insert into dq_test_results(test_id, execution_id, status) select test_id, 'run', 'PASS' from dq_tests",
        "call dq_init()",
        "select count(distinct result_id) as id, count(executed_at) as stamped from dq_test_results",
        "select index_name as id from duckdb_indexes() where table_name in ('dq_tests', 'dq_test_results') "
        "order by index_name",
    ], [(0,), (1,), (2,), (success,), (2, 36, "error", 2, "key"), (2, 2),
        ("idx_dq_test_results_execution_id",), ("idx_dq_test_results_test_id",),
        ("idx_dq_tests_enabled",), ("idx_dq_tests_table_name",)])

    script(binary, plugin, [
        "attach ':memory:' as db", "use db", "begin", "call dq_init()", tables, "rollback", tables,
        "create table dq_tests(n int)", "insert into dq_tests values (5)",
        "select status like 'ERROR: %' as id from dq_init()",
        "select n as id from dq_tests",
    ], [(2,), (0,), (True,), (5,)])
    run = cli(binary, plugin)
    run("call dq_init()", [(success,)])
    run("begin transaction read only; select * from dq_init()", error="reading only")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("package", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    checks(args.iceblood, args.bridge, args.package)
