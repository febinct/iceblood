"""Exercise the C++ package's scalar and table rewrites through the SQL engine."""

import json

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
    run("select 2::bigint as rewrite_me from range(2)", [(2,), (2,)])
    run("select 1 as change_return_type", error="unsupported C++ statement property rewrite")
    run("select 1 as reject_bind", error="statement rejected by post-bind")
    run("select 1 as reject_optimize", error="optimizer rejected the plan")
    for alias in ("lost_column", "change_type", "consume"):
        run(f"select 1 as {alias}", error="unsupported C++ logical plan rewrite")

    # A post-bind rewrite changes the second input row. The optimizer then
    # redirects the first projected column to read that second input column.
    run("select a as rewrite_values, b from (values (5::bigint, 6::bigint), "
        "(7::bigint, 8::bigint)) t(a,b)", [(6, 6), (42, 42)])
    if library.parent.name == "1":
        run("select missing_column as reject_before", error="statement rejected before binding")
        run("select 1 as rewrite_before", error="unsupported C++ pre-bind statement rewrite")
