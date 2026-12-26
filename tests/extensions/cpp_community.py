"""Exercise trusted community C++ binaries, optionally against the identical signed DuckDB installation."""

import argparse
import filecmp
import json
from pathlib import Path
import subprocess
import sys
import tempfile


# Keep expected results here so the Iceblood test can run without DuckDB.
# Use aliases for distinct fields in the CLI's object-per-row JSON output.
CASES = {
    "geography": [
        ("select count(*) from s2_dependencies()", [[5]]),
        ("select count(*) from s2_data_cities()", [[243]]),
    ],
    "raster": [
        ("select count(*) from RT_Drivers()", [[132]]),
    ],
    "pdf": [
        ("select poppler_version()", [["25.07.0"]]),
    ],
    "nanoarrow": [
        ("select nanoarrow_version()", [["0.10.0-SNAPSHOT"]]),
    ],
    "duckpgq": [
        ("select create_csr_vertex(7::integer, 3::bigint, 0::bigint, 1::bigint)", [[1]]),
    ],
    "polyglot": [
        ("select polyglot_optimize('select 1+2 as n', 'duckdb')", [["SELECT 1 + 2 AS n"]]),
        ("select (polyglot_validate('select id from users', 'duckdb')).valid", [[True]]),
        ("select count(*) from polyglot_dialects()", [[34]]),
    ],
    "ossie": [
        ("select model, datasets, fields, metrics from ossie_load('@fixture')", [["inventory", 1, 1, 1]]),
    ],
    "firebird": [
        ("select count(remote_sql) from firebird_last_query()", [[0]]),
        ("select count(*) from firebird_query_log()", [[0]]),
    ],
    "http_request": [
        ("select byte_range(16::bigint, 31::bigint)", [["bytes=16-46"]]),
        ('select (http_range_header(7::bigint, 11::bigint))."Range"', [["bytes=7-17"]]),
    ],
    "duck_schema": [
        ("select target_table, current_version, latest_stored_version from duck_schema_version('no_table')",
         [["no_table", 0, 0]]),
    ],
    "rdf": [
        ("select is_valid_r2rml('@fixture')", [[True]]),
        ("select can_call_inside_out('read_csv')", [[False]]),
    ],
    "stac": [
        ("select id, stac_version from stac_read('@fixture')", [["sample", "1.0.0"]]),
    ],
    "anofox_statistics": [
        ("select (cramers_v_agg(i%2, i%2) * 1000)::bigint from range(10000) t(i)", [[1000]]),
        ("select len(bspline_knots_agg(i::double)) from range(20) t(i)", [[5]]),
    ],
    "anofox_forecast": [
        ("select (ts_stats_agg(timestamp '2024-01-01', i::double)).sum::bigint from range(10000) t(i)",
         [[49995000]]),
        ("select k, s.length as l, s.n_nulls as n, s.sum::bigint as total from "
         "(select i%3 as k, ts_stats_agg(timestamp '2024-01-01' + i * interval '1 day', "
         "case when i%13 = 0 then null else i::double end) filter (where i%5 != 0) as s "
         "from range(16401) t(i) group by i%3) order by k",
         [[0, 4373, 336, 33104028], [1, 4374, 337, 33104027], [2, 4373, 336, 33104032]]),
    ],
    "netquack": [
        ("select extract_host('https://cdn.docs.example.org/part') as h, ip_version('2001:db8::1') as v",
         [["cdn.docs.example.org", 6]]),
        ("select ip_to_int('192.0.2.42')", [[3221226026]]),
        ("select * from extract_query_parameters('https://example.org/?color=blue&id=42') order by 1",
         [["color", "blue"], ["id", "42"]]),
    ],
    "onager": [
        ("select onager_create_graph('iceblood',true)", [[0]]),
        ("select onager_version()", [["0.6.0"]]),
        ("select * from onager_gen_erdos_renyi(4, 1.0, seed:=42) order by src, dst",
         [[0, 1], [0, 2], [0, 3], [1, 2], [1, 3], [2, 3]]),
    ],
    "markdown": [
        ("select md_valid('# Iceblood')", [[True]]),
    ],
    "webbed": [
        ("select html_unescape('A &amp; B')", [["A & B"]]),
        ("select xml_extract_all_text('<p>café</p>'::varchar)", [["café"]]),
    ],
    "panduck": [
        ("select panduck_builtin_format_for('paper.tex')", [["latex"]]),
        ("select panduck_format_for('book.epub')", [["epub"]]),
    ],
    "dmb": [
        ("select selector, property, value from dcs_rules('h1 { color: red; }')", [["h1", "color", "red"]]),
        ("select len(dcs_sheet('h1 { color: red; }'))", [[1]]),
    ],
    "waddle": [
        ("select sum(length(waddle(case when i in (63,64,2047,2048,4096) then null "
         "else 'abcdefghijklmnop' || i::varchar end))) from range(8195) t(i)", [[269164]]),
    ],
    "splink_udfs": [
        ("select soundex('robert') as code, unaccent('Müller') as name", [["R163", "Muller"]]),
        ("select a[1] as x, a[2] as y from (select double_metaphone('smith') as a)", [["SM0", "XMT"]]),
        ("select version, mapping_count from nickname_lookup_versions() order by version", [["v1", 1993]]),
    ],
    "poached": [
        ("select is_valid_sql(s) as valid, num_statements(s) as n from "
         "(values (1,'select 42'), (2,null), (3,'select 7; select 9')) t(i,s) order by i",
         [[True, 1], [None, None], [True, 2]]),
        ("select count(*) from range(8195) t(i) where is_keyword(case when i % 2 = 0 "
         "then 'select' else 'not_a_keyword' end)", [[4098]]),
        ("select a[1] as x, a[2] as y from (select parse_function_names('select max(price), min(a) from t') as a)",
         [["max", "min"]]),
        ("select byte_position, category from tokenize_sql('select x from t') order by byte_position",
         [[0, "KEYWORD"], [7, "IDENTIFIER"], [9, "KEYWORD"], [14, "IDENTIFIER"]]),
        ("select * from parse_columns('select 4 as quantity, price from t', 0::bigint) order by col_index",
         [[0, "quantity"], [1, "price"]]),
        ("select count(*) from sql_keywords()", [[508]]),
    ],
    "duck_pinyin": [
        ("select pinyin_char_romanize('我中国')", [["wo zhong guo"]]),
        ("select pinyin_matches('wu han huang he lou','whh')", [[True]]),
        ("select a[1] as x, a[2] as y from (select pinyin_initials_batch(['北京', '武汉']) as a)", [["b j", "w h"]]),
    ],
    "duck_hunt": [
        ("select status_badge('ERROR') as a, status_badge(1::bigint, 2::bigint) as b", [["[FAIL]", "[FAIL]"]]),
        ("select count(*) from duck_hunt_formats()", [[110]]),
    ],
    "duck_block_utils": [
        ("select duck_block_content(duck_block_text('hello there, extension!')[1])", [["hello there, extension!"]]),
        ("select duck_blocks_to_text(duck_block_heading(3::integer, 'Probe'))", [["Probe"]]),
    ],
    "yaml": [
        ("select yaml_exists('answer: 42'::varchar, '$.answer'::varchar)", [[True]]),
        ("select yaml_value('title: abc'::varchar, '$.title'::varchar)", [["abc"]]),
    ],
    "read_lines": [
        ("select * from parse_lines('alpha\nbeta') order by line_number", [[1, "alpha\n", 0], [2, "beta", 6]]),
    ],
}


FIXTURES = {
    "ossie": ("model.json", """
        {"version":"0.2.0.dev0","name":"inventory",
         "datasets":[{"name":"stock","source":"memory.main.stock","fields":[
           {"name":"amount","expression":{"dialects":[{"dialect":"ANSI_SQL","expression":"amount"}]}}]}],
         "metrics":[{"name":"stock_level","expression":{"dialects":[
           {"dialect":"ANSI_SQL","expression":"SUM(stock.amount)"}]}}]}
    """),
    "rdf": ("mapping.ttl", """
        @prefix rr: <http://www.w3.org/ns/r2rml#> .
        <#reading> a rr:TriplesMap;
          rr:logicalTable [rr:tableName "readings"];
          rr:subjectMap [rr:template "urn:reading:{id}"];
          rr:predicateObjectMap [rr:predicate <urn:value>; rr:objectMap [rr:column "value"]] .
    """),
    "stac": ("item.json", """
        {"stac_extensions":[],"collection":"inventory","stac_version":"1.0.0","type":"Feature",
         "id":"sample","geometry":{"type":"Point","coordinates":[9,4]},"bbox":[9,4,9,4],
         "properties":{"datetime":"2020-02-10T01:02:03Z"},"links":[],"assets":{}}
    """),
}


def queries(name, folder):
    if name not in FIXTURES:
        return CASES[name]
    filename, contents = FIXTURES[name]
    fixture = Path(folder, filename).resolve()
    fixture.write_text(contents, encoding="utf8")
    return [(sql.replace("@fixture", str(fixture).replace("'", "''")), rows) for sql, rows in CASES[name]]


def reference(path, directory):
    # Run in a separate process. LOAD by absolute path assumes a core signature in DuckDB 2.0.1.
    import duckdb

    sql_queries = json.load(sys.stdin)
    if path.stem not in CASES:
        raise ValueError(path.stem)
    with duckdb.connect(config={"extension_directory": directory, "threads": 1,
                                "autoinstall_known_extensions": False, "autoload_known_extensions": False}) as db:
        db.execute(f'load "{path.stem}" from community')
        installed, = db.execute("select install_path from duckdb_extensions() "
                                "where extension_name = ? and loaded", [path.stem]).fetchone()
        if not filecmp.cmp(path, installed, shallow=False):
            raise AssertionError(f"{path} differs from {installed}")
        print(json.dumps([db.execute(sql).fetchall() for sql in sql_queries]))


def run(args, path, folder):
    name = path.stem
    cases = queries(name, folder)
    results = {"name": name, "matched": 0, "total": len(cases), "errors": []}
    if args.reference:
        data = subprocess.check_output([args.reference, "-B", __file__, "--oracle", str(path),
                                        str(args.extension_directory)], text=True, timeout=30,
                                       input=json.dumps([sql for sql, _ in cases]))
        expected = json.loads(data)
    else:
        expected = [rows for _, rows in cases]
    command = [args.iceblood, "--no-init", "--workers", "2", "--mode", "json",
               "--extension", f"{args.bridge.resolve()}={path}"]
    for (sql, _), rows in zip(cases, expected, strict=True):
        try:
            p = subprocess.run([*command, sql], capture_output=True, text=True, timeout=30)
            results.setdefault("partial", p.stderr.count("DuckDB partial:"))
            if p.returncode:
                results["errors"].append([sql, p.returncode, p.stderr[-1024:]])
                if p.returncode < 0 or "extension initialization failed" in p.stderr:
                    break
                continue
            actual = [list(row.values()) for row in json.loads(p.stdout)]
            if json.dumps(actual) != json.dumps(rows):
                results["errors"].append([sql, {"expected": rows, "actual": actual}])
            else:
                results["matched"] += 1
        except (ValueError, subprocess.TimeoutExpired) as e:
            results["errors"].append([sql, str(e)])
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("extensions", type=Path, nargs="+")
    parser.add_argument("--reference", help="Python with matching DuckDB installed")
    parser.add_argument("--extension-directory", type=Path, help="DuckDB community installation root")
    args = parser.parse_args()
    if bool(args.reference) != bool(args.extension_directory):
        parser.error("supply --reference and --extension-directory together")
    failed = False
    for path in args.extensions:
        if path.stem not in CASES:
            parser.error(f"no SQL probe for {path.name}")
        try:
            with tempfile.TemporaryDirectory() as folder:
                result = run(args, path.absolute(), folder)
        except (subprocess.SubprocessError, OSError, ValueError) as e:
            result = {"name": path.stem, "errors": [str(e)]}
        print(json.dumps(result, ensure_ascii=False), flush=True)
        failed |= bool(result["errors"])
    return int(failed)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--oracle"]:
        reference(Path(sys.argv[2]), sys.argv[3])
    else:
        sys.exit(main())
