"""Exercise the C++ package's scalar and table rewrites through the SQL engine."""

import json
import os
from unittest.mock import patch

import cpp_plan_expressions
from check import cli


def checks(binary, bridge, library):
    run = cli(binary, f"{bridge}={library}", lifecycle=("cpp",))

    # Resolve-only callbacks see INTEGERs, then install a BIGINT implementation.
    run("select cpp_resolve(-23::integer)", [(-18,)])
    run("select sum(cpp_resolve((i-4100)::integer)) from range(8201) t(i)", [(8201 * 5,)])
    run("select cpp_resolve(1::bigint)", error="expected INTEGER before resolution")
    run("select cpp_bad_resolve(1::bigint)", error="scalar resolve changed")
    run("select cpp_identity('long dynamic result'::varchar) as s, cpp_identity(i) as n, "
        "typeof(cpp_identity(i::smallint)) as t from range(2) r(i)",
        [("long dynamic result", 0, "SMALLINT"), ("long dynamic result", 1, "SMALLINT")])

    run("select cpp_identity([i, null])[1] as n, cpp_identity([i, null])[2] is null as absent "
        "from range(2) r(i) order by i", [(0, True), (1, True)])

    run("select cpp_inferred([i, 3])[1] as n, cpp_inferred('literal') as s from range(2) t(i) order by i",
        [(0, "literal"), (1, "literal")])
    run("select cpp_quotient(i-3, 2) from range(6) t(i) order by i",
        [(-1,), (-1,), (0,), (0,), (0,), (1,)])
    run("select cpp_quotient(null::bigint, 0)", [(None,)])
    run("select cpp_quotient(7, 0)", error="division by zero")
    run("select cpp_reordered(7, 2)", error="unsupported C++ scalar operator rewrite")

    # A replacement can ignore a NULL input. A null replacement uses the
    # original function's strict NULL policy and initialized local state.
    run("select cpp_rewrite(1, nullif(i, 1), null::varchar) as copied, "
        "cpp_rewrite(2, -8, 'x') as moved, cpp_rewrite(3, i, 'x') as fallback, "
        "cpp_rewrite(3, i, null::varchar) as strict_result, cpp_rewrite(42, i, 'x') as literal "
        "from range(3) t(i) order by i",
        [(0, -8, 7, None, 42), (None, -8, 8, None, 42), (2, -8, 9, None, 42)])
    run("select cpp_rewrite(3, nullif(i, 1), case when i <> 2 then 'x' end) "
        "from range(4) t(i) order by i", [(7,), (None,), (None,), (10,)])
    run("select sum(cpp_rewrite(2, i, 'x')) from range(8193) t(i)", [(sum(range(8193)),)])
    run("select cpp_rewrite(4, 0, 'wrong type')", error="scalar replacement type mismatch")
    run("select cpp_rewrite(5, 0, 'x')", error="rewrite rejected argument")
    run("select cpp_rewrite(6, 0, 'x')", error="scalar requires database modification tracking")

    run("select * from cpp_replace(0)", [])
    run("select r.k, r.n, r.pair[1] as a, r.pair[2] as b, r.label from cpp_replace(4) "
        "r(k, n, pair, label) where k > 0 order by k",
        [(i, None if i == 1 else i, i, i + 1, "replacement text") for i in range(1, 4)])
    run("select sum(id) as s, count(n) as known from cpp_replace(8193)", [(sum(range(8193)), 8192)])
    run("select id, label from cpp_replace(4100) limit 1 offset 2048", [(2048, "replacement text")])
    run("select * from cpp_replace(-1)", error="there is no column missing_column")
    run("select * from cpp_replace(-2)", error="end of the statement")
    run("select * from cpp_replace(-3)", error="there is no table function cpp_replace")

    # A no-op callback must not narrow the DOUBLE operand to the FLOAT column's width.
    run("select x::double = 16777217::double as b from (values (16777216::float)) t(x)", [(False,)])
    run("select x from (values (16777216::float)) t(x) where x::double = 16777217::double", [])

    # Operator, table reference, then ordinary bind/scan, in precedence order.
    run("select projected from cpp_operator(4294967297)", [(4294967297,)])
    run("select id from cpp_operator(0)", [])
    run("select fallback from cpp_operator(null::bigint)", [(29,)])
    run("select * from cpp_operator(-1)", error="unsupported C++ logical operator")

    # post-bind replaces a literal and renames it. Pre- and post-optimization
    # see that change and apply noncommuting updates to the new value.
    result = run("select 2::bigint as rewrite_me, 'a:b' as txt, null::integer as n, "
                 "1.25::decimal(4,2) as d, false as b", [(36, "a:b", None, 1.25, False)])
    assert list(json.loads(result.stdout)[0])[0] == "rewritten"
    run("select 2::bigint as rewrite_me from range(2)", [(36,), (36,)])
    run("select i + 1::bigint as change_math from range(4) t(i) where i < 3::bigint", [(10,), (11,)])
    run("select i = 1::bigint as test_bool from generate_series(0,2) t(i)", [(False,), (False,), (True,)])
    run("select i < 1::bigint or i = 2::bigint as test_or from range(3) t(i)", [(True,), (True,), (False,)])
    run("select i as test_filter from (values (1::bigint), (2::bigint)) t(i) where i < 2::bigint", [(1,), (2,)])
    run("select i as bad_scan from range(1) t(i)", error="unsupported C++ logical plan rewrite")
    run("select i as bad_filter from range(3) t(i) where i < 2::bigint", error="unsupported C++ logical plan rewrite")

    # Replacing a subtree changes both its output bindings and its rows.
    run("select i as replace_root from range(3) t(i)", [(47,)])
    run("select i as empty_result from range(3) t(i)", [])
    run("select i as insert_project from range(2) t(i)", [(19,), (19,)])
    run("select i as replace_optimizer from range(2) t(i)", [(23,), (23,)])
    run("select max(i) as erase_filter from range(5) t(i) where i < 2::bigint", [(4,)])
    run("select i as make_top_n from range(6) t(i) order by i limit 2", [(4,), (3,), (2,)])
    run("select l.i as swap_scans, r.i as other from range(2) l(i) cross join range(4) r(i) "
        "order by l.i, r.i", [(i, j) for i in range(2) for j in range(4)])
    values = " from (values (1::bigint, 10::bigint), (2::bigint, 20::bigint)) t(a,b) where a = 1::bigint"
    run("select b as project_map" + values, [(10,)])
    run("select b as invalid_map" + values, error="unsupported C++ logical plan rewrite")
    run("select a as dummy_map" + values, [(1,)])
    run("select a as placeholder_map" + values, error="unsupported C++ logical plan rewrite")
    run("select l.a as join_map from (values (1::bigint, 10::bigint)) l(a,b) "
        "join (values (1::bigint)) r(c) on l.a = r.c", [(10,)])
    run("select a as order_map, b as other from (values ('a', 10::bigint)) t(a,b) order by 1", [("a", 10)])
    run("with c as materialized (select 7::bigint as x, 13::bigint as y) "
        "select x as repeat_cte, y as second_value from c", [(7, 7)])
    run("select l.i as lost_binding from range(2) l(i) cross join range(4) r(i)",
        error="unsupported C++ logical plan rewrite")
    for alias in ("duplicate_index", "wrong_schema"):
        run(f"select i as {alias} from range(2) t(i)", error="unsupported C++ logical plan rewrite")

    # Bindings on the two sides share a column ordinal but have distinct
    # table indexes. Changing the comparison changes the actual join.
    run("select l.i as change_join from range(4) l(i) join range(4) r(j) on l.i = r.j order by l.i",
        [(0,), (0,), (0,), (1,), (1,), (2,)])
    run("select l.i as bad_join from range(4) l(i) join range(4) r(j) on l.i = r.j",
        error="unsupported C++ logical plan rewrite")
    run("select max(i + 1::bigint) as change_aggregate from range(4) t(i)", [(13,)])
    run("select max(i + 1::bigint) as bad_aggregate from range(4) t(i)",
        error="unsupported C++ logical plan rewrite")
    run("select i as change_sort from range(6) t(i) order by i limit 2 offset 1", [(3,), (2,), (1,)])
    run("select i as bad_sort from range(6) t(i) order by i limit 2 offset 1",
        error="unsupported C++ logical plan rewrite")
    run("select i is null as change_null_test from (values (null::bigint), (3::bigint)) t(i)",
        [(False,), (True,)])
    run("select upper(v) as change_upper from (values ('AbC')) t(v)", [("abc",)])

    run("select row_number() over (order by i) as change_window, i from range(3) t(i) order by i",
        [(3, 0), (2, 1), (1, 2)])
    run("select row_number() over (order by i) as bad_window from range(3) t(i)",
        error="unsupported C++ logical plan rewrite")
    run("select max(i) filter (where i < 1::bigint) as change_filtered from range(4) t(i)", [(2,)])
    run("select i + 1::bigint as change_set from range(2) t(i) union all select 12::bigint order by 1",
        [(10,), (11,), (12,)])
    cte = "with c as materialized (select i + 1::bigint as v from range(2) t(i)) "
    run(cte + "select v as change_cte from c order by v", [(10,), (11,)])
    run(cte + "select v as bad_cte from c", error="unsupported C++ logical plan rewrite")
    run("select (select i + 1::bigint from range(1) t(i)) as change_subquery", [(10,)])
    run("select case when i < 1::bigint then abs(i) else 99::bigint end as change_case "
        "from range(3) t(i) order by i", [(0,), (1,), (99,)])
    run("select cast(i + 1::bigint as varchar) as change_cast from range(2) t(i) order by i",
        [("10",), ("11",)])
    run("select coalesce(v, 1::bigint) as change_coalesce from (values (null::bigint), (7::bigint)) t(v)",
        [(42,), (7,)])

    with patch.dict(os.environ, ICEBLOOD_TRACE_PLANNING="1"):
        cpp_plan_expressions.checks(run)
        # The optimized VALUES retains rows after the last column is pruned.
        # A window over a dummy scan has a zero-column projection below it.
        for sql, rows in (
            ("select i from range(2) t(i)", [(0,), (1,)]),
            ("select 42 as x from (values (1),(2)) t(i)", [(42,), (42,)]),
            ("select count(*) as n from (values (1),(2)) t(i)", [(2,)]),
            ("select row_number() over () as k", [(1,)]),
            ("select count(*) as n from (select i from range(3) t(i) union all "
             "select i from range(2) t(i)) t", [(5,)]),
        ):
            observed = run(sql, rows)
            for phase in ("post_bind", "pre_optimize", "optimize"):
                assert f" {phase} callback 0" in observed.stderr, observed.stderr
                assert f" {phase} unsupported " not in observed.stderr, observed.stderr
            assert "skipped planning callbacks" not in observed.stderr, observed.stderr
            assert "planner and optimizer hooks require" not in observed.stderr, observed.stderr
        skipped = run("select random() is not null as x", [(True,)])
        for phase in ("post_bind", "pre_optimize", "optimize"):
            assert f" {phase} unsupported " in skipped.stderr, skipped.stderr
            assert f"{phase}: skipped planning callbacks for unsupported expression" in skipped.stderr, skipped.stderr
        identity = run("select cpp_identity(i) from range(1) t(i)", [(0,)])
        assert " post_bind callback 0" in identity.stderr, identity.stderr
        assert " post_bind unsupported " not in identity.stderr, identity.stderr

    # SQL value fallback runs only after binding real columns. An extension
    # can decline, return one expression, or veto a built-in value.
    run("select cpp_answer", [(42,)])
    run("select cpp_answer from (values (7)) t(cpp_answer)", [(7,)])
    run("select current_role", [("duckdb",)])
    for name in ("current_user", "current_schema", "current_catalog"):
        run(f"select {name}", error=f"there is no column {name}")
    run("select current_schema, current_catalog from (values (7, 9)) t(current_schema, current_catalog)", [(7, 9)])
    run("select current_schema(), current_catalog()", [("main", "iceberg")])
    run("select cpp_broken_schema, current_schema", error="there is no column missing_schema_column")
    run("select cpp_loop", error="recursive extension SQL value cpp_loop")
    run("select cpp_bad_value", error="invalid extension SQL value cpp_bad_value")
    run("select 1 as change_return_type", error="unsupported C++ statement property rewrite")
    run("select 1 as reject_bind", error="statement rejected by post-bind")
    run("select 1 as reject_optimize", error="optimizer rejected the plan")
    success = run("select 1::bigint as borrow_client", [(42,)])
    rejected = run("select 1::bigint as reject_borrow", error="rejected after replacement")
    for result in (success, rejected):
        assert "planning release: client alive" in result.stderr, result.stderr
    result = run("select (i is not distinct from j) = (j = 1::bigint) as inspect_nulls, "
                 "i = j as strict_eq, i is not distinct from j as same_value "
                 "from (values (null::bigint, 1::bigint), (2::bigint, 2::bigint)) t(i,j)",
                 [(False, None, False), (False, True, True)])
    assert list(json.loads(result.stdout)[0])[0] == "checked_nulls"
    for alias in ("lost_column", "change_type", "consume"):
        run(f"select 1 as {alias}", error="unsupported C++ logical plan rewrite")

    # A post-bind rewrite changes the second input row. The optimizer then
    # redirects the first projected column to read that second input column.
    run("select a as rewrite_values, b from (values (5::bigint, 6::bigint), "
        "(7::bigint, 8::bigint)) t(a,b)", [(6, 6), (42, 42)])
    if library.parent.name == "1":
        run("select missing_column as reject_before", error="statement rejected before binding")
        run("select 1 as rewrite_before", error="unsupported C++ pre-bind statement rewrite")
