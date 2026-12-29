"""Exercise delta_export planning against DuckLake tables with the signed 2.0.1 package."""

import argparse
from pathlib import Path
import subprocess
import tempfile

from cpp_community import last_result, probes


# Reuse the full DuckLake schema from the community comparison.
CATALOG = probes("delta_export")[0][0].rsplit(";", 1)[0] + "; "
MANY = (
    CATALOG
    + "insert into ducklake_snapshot values (55); "
    "insert into ducklake_snapshot_changes values (4,'inserted_into_table:2'), (10,'deleted_from_table:22'), "
    "(44,'changed_table:7,2;'), (12,'changed_table:4'), (55,'changed_table:21'); "
    "insert into ducklake_schema values (3,'public','q',null,true,null), (4,'vacant','v',null,true,null); "
    "insert into ducklake_table values (3,7,'stock','d',null,true,null), (1,4,'log','f',null,true,null), "
    "(1,6,'old','z',null,true,40); "
    "insert into ducklake_data_file values (4,7,1,12,'gone.parquet',true,2,50); "
)
MIXED = MANY + "insert into ducklake_data_file values (4,9,77,null,'live.parquet',true,6,2048); "
READ = "select table_name, data_snapshot from delta_export"
SUMMARY = [["inventory.stock", "no_data_files", None, "Table has 0 parquet files (empty)",
            "Table has no data files (empty table)"]]
ROWS = [["inventory.log", 12], ["inventory.stock", 44], ["public.stock", 44]]
CASES = [
    (CATALOG + "from delta_export()", SUMMARY),
    (CATALOG + "from delta_export(tables := ['stock']::varchar[])", SUMMARY),
    (CATALOG + "update ducklake_table set path='@empty', path_is_relative=false; from delta_export()", SUMMARY),
    (CATALOG.split(";", 2)[2] + "from delta_export()", SUMMARY),
    (CATALOG + "call delta_export(tables := ['sTock'])", SUMMARY),
    (CATALOG + "insert into ducklake_schema values (1,'inventory','schema',null,true,10); "
     "from delta_export(tables := ['stock'])", SUMMARY * 2),
    (CATALOG + "create temp table export_summary as select 17 as sentinel; "
     "select e.sentinel, d.table_name from export_summary e cross join delta_export() d", [[17, "inventory.stock"]]),
    (MANY + READ + "() order by 1", ROWS),
    (MANY + READ + "(schemas := ['INVENTORY']) order by 1", ROWS[:2]),
    (MANY + READ + "(tables := ['Public.stock','log','log']) order by 1", [ROWS[0], ROWS[2]]),
    (MANY + READ + "(tables := ['inventory.stock'], schemas := ['Public']) order by 1", ROWS[1:]),
    (MANY + READ + "(schemas := ['vacant'])", []),
    (MANY + "delete from ducklake_table; select count(*) from delta_export()", [[0]]),
    (MANY + READ + "(tables := ['stock'])", "name the schema"),
    (MANY + READ + "(tables := ['old'])", 'no table "old"'),
    (MANY + READ + "(schemas := ['lost'])", 'no schema "lost"'),
    (MANY + READ + "(tables := [])", "must not be empty"),
    (MANY + READ + "(schemas := [null])", "must not contain null"),
    ("from delta_export()", "ducklake_schema"),
]

# Do not let an empty sibling hide a real export, or a previous Delta
# version survive under a successful status for a now-empty table.
GUARDS = [
    (CATALOG + "attach ':memory:' as __ducklake_metadata_other; from delta_export()", "multiple ducklake metadata"),
    (MIXED + READ + "(tables := ['public.stock'])", [ROWS[2]]),
    (MIXED + READ + "() where table_name = 'public.stock'", "active data files"),
    (CATALOG + "drop table ducklake_snapshot; from delta_export()", "ducklake_snapshot"),
    (CATALOG + "alter table ducklake_snapshot rename column snapshot_id to bogus; from delta_export()", "snapshot_id"),
    (CATALOG + "update ducklake_table set path='@root', path_is_relative=false; from delta_export()",
     "existing delta log"),
    (CATALOG + "update ducklake_table set path='@root', path_is_relative=false, end_snapshot=12; "
     "from delta_export()", "dropped table"),
    (CATALOG + "update ducklake_table set path='https://example.invalid/stock', path_is_relative=false; "
     "from delta_export()", "local data path"),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    command = [args.iceblood, "--no-init", "--workers", "1", "--mode", "json",
               "--extension", f"{args.bridge.resolve()}={args.package.resolve()}"]
    failed = 0
    for query, expected in CASES + GUARDS:
        with tempfile.TemporaryDirectory() as folder:
            log = Path(folder, "_delta_log")
            log.mkdir()
            sentinel = log / "00000000000000000000.json"
            sentinel.write_text("{}")
            sql = query.replace("@root", folder.replace("'", "''"))
            empty = Path(folder, "empty")
            (empty / "_delta_log").mkdir(parents=True)
            (empty / "_delta_log" / "README").write_text("unrelated")
            sql = sql.replace("@empty", str(empty).replace("'", "''"))
            # A direct metadata catalog needs a local default database.
            options = ["--folder", folder] if query.startswith(CATALOG.split(";", 2)[2]) else []
            result = subprocess.run([*command, *options, sql], text=True, capture_output=True, timeout=30)
            if list(log.iterdir()) != [sentinel] or sentinel.read_text() != "{}":
                raise AssertionError(f"modified Delta log during planning: {query}")
        if isinstance(expected, str):
            if result.returncode == 1 and expected in result.stderr.lower():
                continue
        elif result.returncode == 0 and last_result(result.stdout) == expected:
            continue
        print(query[-150:], result.returncode, result.stdout[-400:], result.stderr[-650:], "expected", expected)
        failed += 1
    print(f"{len(CASES) + len(GUARDS) - failed} matched, {failed} failed")
    return int(failed != 0)


if __name__ == "__main__":
    raise SystemExit(main())
