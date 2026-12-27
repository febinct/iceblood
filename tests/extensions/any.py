"""Check the SQL type observed by native ANY parameters before register lowering."""

from check import cli


def checks(binary, path):
    run = cli(binary, path)
    types = ("boolean bigint double varchar integer ubigint blob tinyint smallint utinyint "
             "usmallint uinteger float date time timestamp timestamptz timestamp_ns "
             "timestamptz_ns uuid hugeint uhugeint interval").split()
    cases = [(t, i) for i, t in enumerate(types, 1)]
    cases += [("decimal(38,3)", 0x12603), ("json", 28), ("integer[]", 0x20000)]
    run("select " + ", ".join(f"any_tag(null::{t}) as c{i}" for t, i in cases),
        [tuple(-i for _, i in cases)])
    run("select any_tag(null) as n, any_tag(1) as i, any_tag(1::bigint) as b, any_tag([1, null]) as l, "
        "any_tag('true'::json), any_tag('x' collate nocase)", [(-5, 5, 2, 0x20000, 28, 4)])
    run("select any_tag([1::bigint]), any_tag({'a b':[1::bigint]})", [(0x20001, 0x20002)])
    run("select any_tag(1::bignum), any_tag('010'::bit), any_tag(time_ns '01:02:03'), "
        "any_tag(timetz '12:00:00+01')", [(42, 41, 40, 39)])
    run("select sum(any_tag([i])), any_total([i]) from range(1025) t(i)",
        [(0x20001 * 1025, 1025000000 + 0x20001)])
    run("select any_total(null::bigint[]) from range(0)", [(0x20001,)])
    run("select any_pick(1::bigint) as b, any_pick(1) as i, any_pick('x') as s, any_pick(null::varchar) as n",
        [(100, 5, 4, -4)])
    run("select any_pick(null) as n, any_pick(null::bigint) as b", [(-5, 100)])
    run("select sum(any_payload(i::integer, '-1.234'::decimal(38,3), 'abc')) "
        "from range(8193) t(i)", [(sum(range(8193)),)])
    run("select any_total(i::integer) as a, any_total(i) as b, any_total(null::varchar) as n "
        "from range(8193) t(i)", [(8193000005, 8193000002, 4)])
    run("select any_total(i::tinyint) from range(0) t(i)", [(8,)])
    run("select i % 2 as k, any_total(i::smallint) filter (where i < 3) "
        "from range(6) t(i) group by k order by k", [(0, 2000009), (1, 1000009)])
    run("select * from any_row(null::float)", [(-13,)])
    run("select i, arg from range(3) t(i), lateral any_row(i::smallint) order by i",
        [(0, 9), (1, 9), (2, 9)])
    run("select * from any_row([1::bigint])", [(0x20001,)])
    run("select * from any_bind({'a b':[1::bigint]}, extra := [2::bigint])", [(0x20002, 0x20001, 3)])
    run("select * from any_opts(1::bigint, extra := 2::bigint)", [(2, 2, 3)])
    run("select * from any_opts('x', extra := 1::integer)", [(4, 2, 103)])
    # The positional argument chooses the overload. Its typed keyword
    # option is converted afterwards, including for VARCHAR literals.
    run("select * from any_opts('x', extra := '42')", [(4, 2, 103)])
    run("select * from any_opts('x', extra := 'y')", error="'y' isn't an BIGINT")
    run("select * from any_bind('x')", [(4, -5, 1)])
    run("select * from any_bind(1, extra := null)", [(5, -5, 3)])
    run("select * from any_bind(extra := null::double, item := [1, 2])", [(0x20000, -3, 3)])
    run("select * from any_bind('x', extra := 2::decimal(8,1))", [(4, 0x10801, 3)])
    run("select * from any_bind(1, item := 2)", error="no overload")
    run("select typeof(any_choose(1, 0)) as i, typeof(any_choose(1::bigint, 0)) as b, "
        "any_choose('abc', 0) as s, any_choose(null::tinyint, 6) as n", [("INTEGER", "BIGINT", "abc", None)])
    run("select any_choose([1], 0)[1], any_choose([2::bigint], 0)[1], any_nullary()[1]", [(1, 2, 42)])
    run("select sum(any_choose(i, 0)), sum(any_choose(i, 1)[1]) from range(8193) t(i)",
        [(sum(range(8193)), 8193 * 42)])
    run("select any_choose(1, i::integer) from range(1) t(i)", error="mode must be constant")
    run("select any_choose(1, 2)", error="replaced its output vector")
    run("select any_choose(1, 3)", error="invalid nested extension result")
    run("select typeof(any_choose(1, 4))", error="failed to resolve")
    run("select any_choose(1, 5)", error="unsupported extension type")
    run("select any_choose(1, 7)", error="scalar resolver must return one column")
    for invalid in ("no_resolve", "fixed_resolve"):
        cli(binary, f"{path}={invalid}")("select 1", error="invalid scalar resolver")
    cli(binary, f"{path}=agg_resolve")("select 1", error="invalid aggregate resolver")
    cli(binary, f"{path}=table_resolve")("select 1", error="unsupported extension flags")
    for invalid in ("result", "column", "child"):
        cli(binary, f"{path}={invalid}")("select 1", error="unsupported extension type")
    cli(binary, f"{path}=duplicate")("select 1", error="duplicate")
