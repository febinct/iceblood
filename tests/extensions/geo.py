"""Spatial descriptors, CRS overloads and JSON through the native ABI."""

from struct import pack

from check import cli


def checks(binary, path):
    run = cli(binary, path)
    for config, error in [
        ("raw", "unsupported extension type"), ("storage", "requires BLOB storage"),
        ("fields", "invalid nested extension type descriptor"), ("null-crs", "invalid extension CRS"),
        ("bad-crs", "extension CRS isn't UTF-8"),
    ]:
        cli(binary, f"{path}={config}")("select 1", error=error)

    run("select typeof(geo_echo(st_point(1,2))) as t, st_astext(geo_echo(st_point(1,2))) as wkt, "
        "st_crs(geo_echo(st_setcrs(st_point(1,2),'EPSG:3857'))) as crs, "
        "st_crs(geo_echo(st_setcrs(st_point(1,2),'EPSG:4326'))) as other_crs, "
        "geo_echo(null::geometry) is null as missing", [("GEOMETRY", "POINT (1 2)", "EPSG:3857", "EPSG:4326", True)])
    run("select geo_earth(st_setcrs(st_point(1,2),'EPSG:3857'))", error="no overload of geo_earth")
    run("select geo_earth('POINT(1 2)'::geography('EPSG:4326'))", error="no overload of geo_earth")
    run("select typeof(geo_echo(g)) as t, st_astext(geo_echo([g,null])[1]) as p, "
        "geo_echo([g,null])[2] is null as missing from (select 'POINT(3 4)'::geography('EPSG:4326') as g)",
        [("GEOGRAPHY('EPSG:4326')", "POINT (3 4)", True)])
    run("select typeof(geo_echo('[]')) as t, typeof(geo_echo('[]'::json)) as j, "
        """geo_echo('{"k": "café"}'::json)::varchar as raw, geo_echo(null::json) is null as missing""",
        [("VARCHAR", "JSON", '{"k": "café"}', True)])
    run("select st_astext(location), st_crs(location), typeof(info), info::varchar from geo_rows()",
        [("POINT (0 0)", "EPSG:3857", "JSON", '{"n":2}')])
    cli(binary, f"{path}=change")("select * from geo_rows()", error="schema changed between describe and init")

    # Verify the byte order independently, including the nested length prefix.
    point = pack("<BIdd", 1, 1, 1.25, -2.5)
    big = pack(">BIdd", 0, 1, 1.25, -2.5)
    run(f"select hex(geo_bytes(geo_value(unhex('{big.hex()}')))), "
        f"st_crs(geo_custom(unhex('{point.hex()}')))", [(point.hex().upper(), 'GEOGCRS["WGS",ID["OGC","Q1"]]')])
    crs = 'GEOGCRS["WGS",ID["OGC","Q1"]]'
    run("select st_crs(g), typeof(g), st_astext(g), st_crs(h), typeof(h) "
        f"from (select geo_custom_geography(unhex('{point.hex()}')) as g, "
        f"'POINT(1 2)'::geography('{crs}', 'karney') as h)",
        [(crs, f"GEOGRAPHY('{crs}')", "POINT (1.25 -2.5)", crs, f"GEOGRAPHY('{crs}', 'karney')")])
    collection = pack(">BII", 0, 7, 2) + point + big
    run(f"select hex(geo_bytes(geo_value(unhex('{collection.hex()}'))))",
        [((pack("<BII", 1, 7, 2) + point * 2).hex().upper(),)])

    def feature(g, doc):
        return (pack("<BI", 1, len(g)) + g + pack("<BI", 1, len(doc)) + doc).hex()

    doc = b'{"n":2}'
    run(f"select st_astext(geo_echo(f).g), st_crs(geo_echo(f).g), geo_echo(f).doc::varchar, hex(geo_pack(f)) "
        f"from (select geo_feature(unhex('{feature(big, doc)}')) as f)",
        [("POINT (1.25 -2.5)", "EPSG:4326", doc.decode(), feature(point, doc).upper())])
    run("select count(geo_echo(case when i % 2 = 0 then st_point(i,0) end)) from range(2048) t(i)", [(1024,)])

    for bad in [point[:-1], point + b"x", b"\x02" + point[1:], pack("<BII", 1, 3, 2**32 - 1),
                pack("<BII", 1, 5, 1) + point, pack("<BII", 1, 1004, 1) + point,
                pack("<BII", 1, 7, 1) * 16 + point, pack("<BII", 1, 0x20000001, 4326) + point[5:]]:
        run(f"select geo_value(unhex('{bad.hex()}'))", error="invalid nested extension result")
    for bad in [b'{"a":}', b'"\xff"', b"[]" + b"null", b"[" * 1001 + b"]" * 1001]:
        run(f"select geo_json(unhex('{bad.hex()}'))", error="invalid JSON")
    for bad in [feature(point[:-1], doc), feature(point, b"{")]:
        run(f"select geo_feature(unhex('{bad}'))", error="invalid nested extension result")
