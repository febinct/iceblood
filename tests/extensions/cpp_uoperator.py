"""Exercise operator binding through the parser fallback and query gate."""

import json
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

from check import cli
from check_cpp import build, package


def checks(run):
    run("select 17", [(17,)])
    result = run("emit_op\n /* preserved */ 42", [(42,)])
    if json.loads(result.stdout) != [{'quoted"name': 42}]:
        raise AssertionError(result.stdout)
    exact = "0.12345678901234567890123456789012345678"
    # Nested columns retain their SQL display spelling in the JSON string.
    nested = f"[{exact[1:]}, NULL]"
    result = run("emit_op decimal", [(float(exact), None, nested)])
    if json.loads(result.stdout, parse_float=str) != [{"amount": exact, "missing": None, "nested": nested}]:
        raise AssertionError(result.stdout)
    result = run("emit_op decimal_rows", [(float(exact),), (None,)])
    if json.loads(result.stdout, parse_float=str) != [{"amount": exact}, {"amount": None}]:
        raise AssertionError(result.stdout)
    run("emit_op rows", [(42,), (47,)])
    run("emit_op project", [(42,), (47,)])
    run("emit_op sorted", [(42,)])
    run("emit_op bad_key", error="unsupported C++ operator extension plan")
    run("emit_op bad_limit", error="unsupported C++ operator extension plan")
    run("emit_op invalid", error="unsupported C++ operator extension plan")
    run("emit_op write", error="unsupported C++ operator extension plan")
    run("emit_op reject", error="operator rejected input")
    run("emit_op missing", error="no matching operator")
    run("emit_op retained", [(10,)])
    run("emit_op wrong", error="unsupported C++ operator extension plan")
    run("emit_op stale", error="unsupported C++ operator extension plan")
    run("emit_op weak", error="bad_weak_ptr")
    run("emit_op unsafe", error="parser extensions must return a single query")


def standalone_checks(run):
    run("select 17", [(17,)])
    run("select operator_value", [(42,), (47,)])
    run("select operator_unused", error="there is no column operator_unused")
    run("select operator_veto", error="operator veto")
    run("select operator_write", error="unsupported C++ operator extension plan")


def physical_checks(run):
    run("select 42::bigint as tap_ok", [(42,)])
    run("select null::bigint as tap_null", [(None,)])
    run("select 'a' as tap_text", [("a",)])
    run("select i + 1 as tap_many from range(3001) r(i)", [(i + 1,) for i in range(3001)])
    run("select 17 as tap_child", error="tap saw child of 1 rows")
    run("select i + 1 as tap_finalize from range(9) r(i)", error="tap finalized 9 rows")
    run("select 42::bigint as tap_change", error="tap changed a column value")
    run("select 42 as tap_drop", error="tap changed cardinality")
    run("select 42 as tap_opaque", error="unsupported C++ physical operator")
    run("select 41::bigint as op_add", [(42,)])
    run("select 20::bigint as op_chain", [(42,)])
    run("select i * 3 as op_input from range(3) r(i)", [(3,), (6,), (9,)])
    run("select i + 1 as op_first from range(3001) r(i)", [(1,), (2049,)])
    run("select i + 1 as op_twice from range(3) r(i)", [(2,), (3,), (4,), (3,), (4,), (5,)])
    run("select i + 1 as op_flush from range(3001) r(i)", [(3001,), (3002,)])
    run("select 42 as op_drop", [])
    run("select 42 as op_end", [])
    run("select 'a' as op_copy, null::bigint as nil, 18446744073709551616::hugeint as wide",
        [("a", None, 18446744073709551616)])
    run("select 42 as op_invalid", error="changed output column count")
    run("select 42 as op_blocked", error="unsupported C++ physical operator")


def prepare_checks(binary, bridge, operator, planning):
    run = cli(binary, f"{bridge}={operator}", f"{bridge}={planning}", options=("--explain",))
    run("select 1 as reject_before", error="statement rejected before binding")
    run("emit_op veto", error="statement rejected before binding")


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        binary = Path(tmp).resolve() / "operator.so"
        build(binary, "cpp_uoperator.cpp")
        for patch in (0, 1):
            fixture = binary.with_name(f"operator{patch}.duckdb_extension")
            fixture.write_bytes(binary.read_bytes())
            package(fixture, version=f"v2.0.{patch}")
            checks(cli(sys.argv[1], f"{Path(sys.argv[2]).resolve()}={fixture}"))
            standalone = binary.with_name("standalone.duckdb_extension")
            standalone.write_bytes(fixture.read_bytes())
            standalone_checks(cli(sys.argv[1], f"{Path(sys.argv[2]).resolve()}={standalone}"))
            physical = binary.with_name("physical.duckdb_extension")
            physical.write_bytes(fixture.read_bytes())
            physical_checks(cli(sys.argv[1], f"{Path(sys.argv[2]).resolve()}={physical}", workers=1))
        cli(sys.argv[1], f"{Path(sys.argv[2]).resolve()}={standalone}", options=("--explain",))(
            "select operator_veto", error="operator veto")
        planning = binary.with_name("cppplanning.duckdb_extension")
        build(planning, "cpp_planning.cpp", ["-DIB_DUCKDB_PATCH=1"])
        package(planning)
        prepare_checks(sys.argv[1], Path(sys.argv[2]).resolve(), fixture, planning)
