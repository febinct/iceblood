"""Exercise session registry storage with the signed anofox_scenario package."""

import argparse
from pathlib import Path
import subprocess
import tempfile

from cpp_community import last_result


# Each case opens a new session. Match the public schema and results of
# the 2.0.1 package, including the sequence across a rolled-back insert.
CASES = [
    ("call scenario_create('North', 'O''Brien'); call scenario_freeze('North'); "
     "create scenario child from North; "
     "select scenario_id, name, mode, frozen, parent, created_at is not null, description, merged_at "
     "from (show scenarios) order by scenario_id",
     [[1, "North", "delta", True, None, True, "O'Brien", None],
      [2, "child", "delta", False, "North", True, None, None]]),
    ("create scenario a; begin; freeze scenario a; create scenario b; rollback; "
     "select * from scenario_create('A', mode := 'DELTA'); "
     "select scenario_id, name, frozen from scenario_list() order by scenario_id",
     [[1, "a", False], [3, "A", False]]),
    ("begin; create scenario a; freeze scenario a; rollback; show scenarios", []),
    ("begin; create scenario a; commit; begin; freeze scenario a; commit; "
     "begin; unfreeze scenario a; drop scenario a; rollback; select frozen from scenario_list()",
     [[True]]),
    ("create scenario parent; create scenario child from parent; drop scenario child; "
     "drop scenario parent; call scenario_drop('parent', if_exists := true)", [[False]]),
    ("create temp table registry as select 17 as n; drop scenario if exists missing; "
     "create scenario a; call scenario_create('b', from_scenario := 'a'); "
     "select r.n, c.name as child_name, p.name as parent_name from registry r cross join scenario_list() c "
     "join (show scenarios) p on c.parent = p.name", [[17, "b", "a"]]),
    ("create scenario a; create or replace temp view v as select name, frozen from scenario_list(); "
     "alter scenario a freeze; select * from v", [["a", True]]),
    ("create scenario abc; set current_dialect='scenario'; freeze scenario abc; "
     "select name, frozen from (show scenarios)", [["abc", True]]),
    ("create scenario a; select count(*) from (show scenarios)", [[1]]),
    ("create scenario one; begin; freeze scenario one; select frozen from scenario_list()", [[True]]),
    ("create scenario a; drop scenario a; create scenario a; select scenario_id from scenario_list()", [[2]]),
    ("attach ':memory:' as aux; use aux; create scenario a; "
     "create view v as select name from scenario_list(); from v", [["a"]]),
    ("create scenario local_world; attach ':memory:' as other; use other; "
     "create scenario remote_world; select name from scenario_list()", [["remote_world"]]),
]

ERRORS = [
    ("create scenario a; create scenario a", "already exists"),
    ("drop scenario missing", "not found"),
    ("create scenario a; freeze scenario A", "not found"),
    ("create scenario a; create scenario b from a; drop scenario if exists a", "branch from it"),
    ("create scenario b from absent", "not found"),
    ("call scenario_create('main')", "reserved"),
    ("begin transaction read only; create scenario a", "read-only"),
    ("create materialized scenario a", "local delta scenarios"),
    ("select * from scenario_create('a', base := 'foreign')", "local delta scenarios"),
    ("select * from (select * from scenario_create('a'))", "standalone"),
    ("create scenario a; select * from scenario_diff_summary('a')", "native scenario storage"),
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
    for query, expected in CASES + ERRORS:
        sql = f"set active_grammar_extensions=['scenario']; {query}"
        with tempfile.TemporaryDirectory() as folder:
            result = subprocess.run([*command, "--folder", folder, sql], text=True, capture_output=True, timeout=30)
        if isinstance(expected, str):
            if result.returncode == 1 and expected in result.stderr.lower():
                continue
        elif result.returncode == 0 and last_result(result.stdout) == expected:
            continue
        print(query, result.returncode, result.stdout[-512:], result.stderr[-1024:], "expected", expected)
        failed += 1
    print(f"{len(CASES) + len(ERRORS) - failed} matched, {failed} failed")
    return int(failed != 0)


if __name__ == "__main__":
    raise SystemExit(main())
