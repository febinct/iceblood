"""Exercise the same nested C vectors and owned values in DuckDB v2 and Iceblood."""

from check import build, cli, package, reference


def scalars(run):
    run("select i, length(xs) as n, xs[1] as first_item, xs[2] as missing, xs[3] as last_item "
        "from (select i, duck_nested_triplet(nullif(i, 2)) as xs from range(4) t(i)) order by i",
        [(0, 0, None, None, None), (1, 3, 1, None, 42), (2, None, None, None, None), (3, 3, 3, None, 42)])
    run("select r[1].label as label, r[1].items[1] as n, r[1].items[2] as missing, "
        "r[2] is null as absent, length(r[3].items) as empty, m['b'] is null as no_value "
        "from (select m, m['a'] as r from (select duck_nested_echo(map(['a', 'b'], "
        "[[{'label':'tea', 'items':[5::bigint, null]}, null, {'label':null, 'items':[]::bigint[]}], null])) as m))",
        [("tea", 5, None, True, 0, True)])
    run("select duck_nested_echo(null::map(varchar, struct(label varchar, items bigint[])[])) is null",
        [(True,)])
    run("select i, r[1].label as label, r[2] is null as absent, length(r[1].items) as n, "
        "r[1].items[1] as first_item, r[1].items[3] as last_item "
        "from (select i, duck_nested_echo(duck_nested_wrap(duck_nested_triplet(nullif(i, 2))))"
        "['a long café label'] as r from range(4) t(i)) order by i",
        [(i, "a long café label", True, n, first, last) for i, n, first, last in
         [(0, 0, None, None), (1, 3, 1, 42), (2, None, None, None), (3, 3, 3, 42)]])
    # Several batches, changing offsets, NULL parents and children, out-of-line strings.
    run("select count(r), sum(length(r[1].label)), sum(r[1].items[1]), count(r[1].items[2]), count(r[2]) "
        "from (select duck_nested_echo(case when i % 5 <> 0 then map(['a'], "
        "[[{'label':'prefix-long-' || i::varchar, 'items':duck_nested_triplet(i)}, null]]) end)['a'] as r "
        "from range(9001) t(i))",
        [(7200, sum(len(f"prefix-long-{i}") for i in range(9001) if i % 5),
          sum(i for i in range(9001) if i % 5), 0, 0)])


def leaves(run):
    run("select typeof(duck_plus_millis(x)) as t, epoch_us(duck_plus_millis(x)) as us "
        "from (values ('1969-12-31 23:59:58'::timestamp_s), (null), ('1970-01-01 00:00:04'::timestamp_s)) t(x) "
        "order by x nulls last", [("TIMESTAMP_MS", -1877000), ("TIMESTAMP_MS", 4123000), ("TIMESTAMP_MS", None)])
    fields = {
        "t": "(-128)::tinyint", "d4": "'-123.4'::decimal(4,1)", "d9": "'1234567.89'::decimal(9,2)",
        "d18": "'-123456789012345.678'::decimal(18,3)", "d38": "'18446744073709551617'::decimal(38,0)",
        "u": "'00112233-4455-6677-8899-aabbccddeeff'::uuid", "iv": "interval '3 months -2 days -10 microseconds'",
        "w": f"'{2**128 - 1}'::uhugeint", "h": f"'{-2**100}'::hugeint", "b": "unhex('00ff00112233445566778899abcdef')",
        "ts": "'1969-12-31 23:59:59.999999999'::timestamp_ns", "f": "2.5::float", "x": f"'{2**64 - 1}'::ubigint",
        "seconds": "'1969-12-31 23:59:58'::timestamp_s", "millis": "'1970-01-01 00:00:01.250'::timestamp_ms",
    }
    row = "{" + ", ".join(f"'{k}': {v}" for k, v in fields.items()) + "}"
    same = ", ".join(f'r."{k}" = {v} as same_{k}' for k, v in fields.items())
    run(f"select {same} from (select duck_nested_leaves({row}) as r)", [(True,) * len(fields)])


def aggregates(run):
    run("select duck_nested_bounds([i]) is null from range(0) t(i)", [(True,)])
    run("select duck_nested_bounds([null::bigint]) is null from range(9)", [(True,)])
    run("select k, xs[1] as low, xs[2] as high from (select i % 3 as k, "
        "duck_nested_bounds(duck_nested_triplet(i)) filter (where i % 7 <> 0) as xs "
        "from range(18007) t(i) group by i % 3) order by k",
        [(0, 3, 18006), (1, 1, 18001), (2, 2, 18005)])
    run("select duck_nested_bounds([i, null, -123::bigint]) from range(10) t(i)", error="rejected nested element")


def common(run):
    scalars(run)
    leaves(run)
    aggregates(run)


def checks(binary, bridge, include, folder):
    import duckdb

    fixture = folder / "duck_nested_v2.duckdb_extension"
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        build("duck_nested_v2.c", include, fixture)
        package(fixture, db.execute("pragma platform").fetchone()[0])
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        common(reference(db))
    run = cli(binary, f"{bridge}={fixture}", lifecycle=("duck_nested",))
    common(run)
    run("select duck_nested_triplet(-999::bigint)", error="invalid DuckDB nested vector")
