"""Run the stable nested C extension against DuckDB and Iceblood."""

import duckdb

from check import build, cli, reference
from check_v1 import package


def queries(run):
    run("select v1_ticks(x::timestamp_s) as s, v1_ticks(x::timestamp_ms) as ms, v1_ticks(x) as us "
        "from (values (timestamp '1969-12-31 23:59:58.750')) t(x)", [(-1, -1250, -1250000)])
    run("select typeof(v1_sec(i)) as s, typeof(v1_ms(i)) as ms, epoch_us(v1_sec(i)) as s_us, "
        "epoch_us(v1_ms(i)) as ms_us from (values (-3::bigint), (12)) t(i) order by i",
        [("TIMESTAMP_S", "TIMESTAMP_MS", -3000000, -3000), ("TIMESTAMP_S", "TIMESTAMP_MS", 12000000, 12000)])
    run("select v1_sec(null::bigint) is null as s, v1_ms(null::bigint) is null as ms", [(True, True)])
    run("select v1_ticks('-infinity'::timestamp_s) as low, v1_ticks('infinity'::timestamp_ms) as high, "
        "isinf(v1_sec(9223372036854775807::bigint)) as pos, isinf(v1_ms((-9223372036854775807)::bigint)) as neg",
        [(-(2**63 - 1), 2**63 - 1, True, True)])
    run("select v1_list_lengths(5::bigint) as base, "
        "v1_list_lengths(3::bigint, [1, null], ['a'], [map(['x'], [1])]) as total", [(5, 7)])
    run("select v1_casts(1::bigint)", [(1,)])
    run("select x['a'][1].label as s, x['a'][1].items[3] as n, x['a'][1].items[2] is null as missing, "
        "x['a'][2] is null as no_row, length(x['b']) as empty, x['c'] is null as no_list "
        "from (select v1_echo(map(['a','b','c'], [[{'label':'long string café', "
        "'items':[1::bigint, null, -3]}, null], [], null])) as x)",
        [("long string café", -3, True, True, 0, True)])
    run("select x.d = date '1969-12-31' as d, x.b as b, x.f as f, hex(x.bin) as bytes, "
        "typeof(x.b) as narrow, typeof(x.f) as single_type from "
        "(select v1_leaves(map([18446744073709551615::ubigint], [{'d':date '1969-12-31', "
        "'b':(-128)::tinyint, 'f':2.5::float, 'bin':unhex('00ff00112233445566778899abcdef')}]))"
        "[18446744073709551615::ubigint] as x)",
        [(True, -128, 2.5, "00FF00112233445566778899ABCDEF", "TINYINT", "FLOAT")])
    run("select x.id::varchar as id, x.d4::varchar as d4, x.d9::varchar as d9, x.d18::varchar as d18, "
        "x.d38::varchar as d38, x.h::varchar as h, x.u::varchar as u, "
        "x.iv = interval '3 months -2 days -10 microseconds' as iv from (select v1_rich(1::bigint) as x)",
        [("00112233-4455-6677-8899-aabbccddeeff", "-999.9", "1234567.89", "123456789012345.678",
          "1844674407370955.1617", str(-2**64), str(2**128 - 1), True)])
    run("select sum(x.items[1]) as total, count(x.items[2]) as n, min(x.label) as label from "
        "(select v1_constant(i)['a'][1] as x from range(4099) t(i))",
        [(-7 * 4099, 0, "constant string")])
    run("select x.label as label, x.items[1] as first_value, x.items[2] as missing, x.items[3] as last_value "
        "from (select i, v1_row(i) as x from range(2) t(i)) order by i",
        [("café", 0, None, 10), ("a string longer than twelve bytes", 1, None, 10)])
    run("select count(*) from (select i, v1_copy(v1_row(i)) as x from range(4099) t(i)) "
        "where x.items[1] = i and x.items[2] is null and x.items[3] = 10 and "
        "x.label = case when i % 2 = 0 then 'café' else 'a string longer than twelve bytes' end",
        [(4099,)])
    # A full batch writes more child elements than the top-level vector can hold.
    run("select k, s.total as total, s.n as n from (select i % 3 as k, v1_stats(v1_row(i).items) as s "
        "from range(12001) t(i) group by i % 3) order by k",
        [(k, sum(i + 10 for i in range(k, 12001, 3)), 2 * len(range(k, 12001, 3))) for k in range(3)])
    run("select s.total as total, s.n as n from (select v1_stats(x) as s from "
        "(values (null::bigint[]), ([]::bigint[]), ([null]::bigint[])) t(x))", [(None, 0)])
    run("select v1_stats([i, null, i - 5123]) from range(9000) t(i)", error="rejected nested element")


def checks(binary, bridge, include, folder):
    fixture = folder / "duck_nested_v1.duckdb_extension"
    build("duck_nested_v1.c", include, fixture)
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        package(fixture, db.execute("pragma platform").fetchone()[0], "v1.5.6")
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        queries(reference(db))
    run = cli(binary, f"{bridge}={fixture}", lifecycle=("nested_v1",))
    queries(run)
    # The host elides NULL rows before dispatching a strict callback, even
    # when that callback copies only the input data and no validity mask.
    run("select epoch_us(v1_sec(i)) as s, epoch_us(v1_ms(i)) as ms "
        "from (values (-3::bigint), (null)) t(i) order by i nulls last", [(-3000000, -3000), (None, None)])
    run("select v1_list_lengths(0::bigint, 43)", error="no overload")
    run("select v1_sec(9223372036855::bigint)", error="timestamp out of range")
    run("select v1_ms((-9223372036854776)::bigint)", error="timestamp out of range")
    run("select v1_broken(1::bigint)", error="DuckDB list entry out of bounds")
    run("select v1_broken(2::bigint)", error="DuckDB vector memory limit")
    run("select v1_nodes(1::bigint)", [(4095,)])
    print("ok DuckDB C v1 nested types", flush=True)
