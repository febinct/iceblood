"""DuckDB C v2 GEOMETRY vectors, type aliases and concrete ANY arguments."""

from check import build, cli, package, reference


def queries(run, duck=False):
    point = "010100000000000000000000400000000000000840"
    big = "000000000140000000000000004008000000000000"
    srid = "0101000020E6100000" + point[10:]
    for wkb in (point, big, srid):
        run(f"select hex(st_aswkb(duck_wkb(unhex('{wkb}'))))", [(point,)])
    run(f"select st_astext(duck_try_wkb(unhex(x))) from "
        f"(values (1, '{big}'), (2, '0101'), (3, null), (4, '{point}')) t(i,x) order by i",
        [("POINT (2 3)",), (None,), (None,), ("POINT (2 3)",)])
    run(f"select st_astext(shape) as pt, st_crs(shape) as crs from duck_geo_table(unhex('{point}')) "
        "where shape is not null", [("POINT (2 3)", "OGC:CRS84")])
    run(f"select count(*) as n, count(shape) as m from duck_geo_table(unhex('{point}'))", [(2, 1)])
    run("select st_astext(x[1]) as first_pt, x[2] is null as missing from "
        "(select duck_geo_list(['POINT (4 5)'::geometry, null]) as x)", [("POINT (4 5)", True)])
    run("select duck_geo_kind(null::bigint) as a, duck_geo_kind(3::integer) as b, "
        "duck_geo_kind('POINT EMPTY'::geometry) as c", [("BIGINT", "INTEGER", "GEOMETRY")])
    run("""select typeof(doc) as t, doc::varchar as v from
           (select duck_geo_json('{"x":2}'::json) as doc)""", [("JSON", '{"x":2}')])
    run("select duck_geo_kind([1, 2]) as xs, duck_geo_kind({'a': [1, null]}) as nested, "
        "duck_geo_kind('POINT (2 3)'::geometry('OGC:CRS84')) as shape",
        [("LIST", "STRUCT", "GEOMETRY")])
    if not duck:
        run("select duck_geo_kind(null::geography('OGC:CRS84','karney'))", error="no native GEOGRAPHY type")
    # This type has no SQL cast from BLOB in DuckDB. Iceblood supplies its storage type.
    opaque = "null::opaque_point" if duck else "unhex('001122')"
    run(f"select duck_opaque_kind({opaque})", [("opaque_point",)])
    run("select duck_wkb(unhex('0101'))", error="Could not convert BLOB to GEOMETRY")
    # Truncated child, inconsistent child dimensions, wrong member of a multipoint and trailing data.
    for bad in ("010700000001000000", "01070000000100000001E9030000" + point[10:] + "00" * 8,
                "010400000001000000010200000000000000", point + "ff"):
        run(f"select duck_try_wkb(unhex('{bad}')) is null", [(True,)])


def checks(binary, bridge, include, folder):
    import duckdb

    fixture = folder / "geo_v2.duckdb_extension"
    build("geo_v2.c", include, fixture)
    with duckdb.connect(config={"allow_unsigned_extensions": "true"}) as db:
        package(fixture, db.execute("pragma platform").fetchone()[0], "v" + duckdb.__version__)
        db.execute("load '" + str(fixture).replace("'", "''") + "'")
        queries(reference(db), duck=True)
    queries(cli(binary, f"{bridge}={fixture}"))
