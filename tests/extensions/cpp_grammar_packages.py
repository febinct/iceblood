"""Check signed package grammar results and diagnostics against DuckDB 2.0.1 expectations."""

import argparse
from pathlib import Path
import subprocess
import tempfile

from cpp_community import last_result


# Each probe has a fresh process. An audit statement returns SQL without
# reading the source tables or opening any external service.
CASES = {
    "anofox_similarity": [
        ("similarity search sql from items using wl kernel (depth 4) with (min_similarity = 0.1)",
         [["SELECT * FROM find_similar_materials_wl_kernel(10, materials_table := 'items', "
           "iterations := 4, min_similarity := 0.1)"]]),
        ("similarity analogs sql of from items movements stocks in bom top 4",
         [["SELECT * FROM cold_start_analogs(4, materials_table := 'items', bom_table := 'bom', "
           "movements_table := 'stocks')"]]),
        ("similarity predecessors sql of from items",
         [["SELECT * FROM infer_predecessors(materials_table := 'items')"]]),
        ("similarity bom sql explode 'x' depth 1 from heads, parts",
         [["SELECT * FROM bom_explosion_1level('x', 'heads', 'parts')"]]),
        ("similarity movements sql from stock min quantity 2",
         [["SELECT * FROM filter_recent_movements('stock', 365, 2)"]]),
        ("select struct_extract(similarity satisfies '1 mm' for '1 mm' lang ['en'] with (tol = 0.1), 'rule')",
         [["point"]]),
    ],
    "dax_sql": [
        ("with v as (select * from (show semantic views)) select count(*) from v", [[0]]),
    ],
    "yardstick": [
        ("create table sales(year integer, region varchar, amount integer); "
         "insert into sales values (2024,'A',1), (2025,'B',2); "
         "select region, aggregate(amount) at (all region) as total from sales where year=2024 group by region",
         [["A", 3]]),
    ],
    "anofox_scenario": [
        ("create scenario test; alter scenario test freeze; select name, mode, frozen from (show scenarios)",
         [["test", "delta", True]]),
        ("create scenario test; freeze scenario test; unfreeze scenario test; drop scenario test; show scenarios", []),
        ("create table t(v integer); insert into t values (4); "
         "select * from (what if (update t set v=8) compare (select v from t)) order by 1",
         [["main", 4], ["what_if", 8]]),
        ("create table t(v integer); insert into t values (4); "
         "select q.v as hypothetical, t.v as original from (what if (update t set v=8) select v from t) q cross join t",
         [[8, 4]]),
    ],
    "semantic_layer": [
        ("drop semantic view if exists v", [["Drop statement executed successfully (V already dropped)."]]),
        ("create table sales(region varchar, amount integer); "
         "insert into sales values ('x',1), ('x',2), ('y',5); "
         "create semantic view model tables (s as sales) dimensions (s.region as region) metrics (s.total as sum(amount)); "
         "select * from semantic_view(model dimensions region metrics total) order by region",
         [["x", 3], ["y", 5]]),
    ],
}


# A successful translation can still reach a private storage or binder call.
# Keep the stock rows above for comparison when those services become available.
# Require a specific diagnostic before accepting any of these refusals.
GUARDS = {
    ("anofox_scenario", "create scenario"): "attached in read-only mode",
    ("semantic_layer", "create table"): "TableCatalogEntry::GetScanFunction",
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("packages", nargs="+", type=Path)
    args = parser.parse_args()
    matched = refused = failed = 0
    for package in args.packages:
        name = package.stem
        grammar = name.removeprefix("anofox_")
        command = [args.iceblood, "--no-init", "--workers", "1", "--mode", "json",
                   "--extension", f"{args.bridge.resolve()}={package.resolve()}"]
        for query, expected in CASES[name]:
            sql = f"set active_grammar_extensions=['{grammar}']; {query}"
            with tempfile.TemporaryDirectory() as folder:
                result = subprocess.run([*command, "--folder", folder, sql], text=True, capture_output=True, timeout=30)
            actual = None if result.returncode else last_result(result.stdout)
            guard = next((reason for (package_name, prefix), reason in GUARDS.items()
                          if name == package_name and query.startswith(prefix)), None)
            if guard and result.returncode == 1 and guard in result.stderr:
                refused += 1
                continue
            warning = "does not preserve outer WHERE" in result.stderr
            if actual != expected or (name == "yardstick" and not warning):
                print(name, query, result.returncode, actual, "expected", expected, result.stderr[-1024:])
                failed += 1
            else:
                matched += 1
    print(f"{matched} matched, {refused} unsupported, {failed} unexpected")
    return int(failed != 0)


if __name__ == "__main__":
    raise SystemExit(main())
