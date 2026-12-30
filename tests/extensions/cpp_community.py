"""Exercise trusted community binaries with their matching adapter and optional signed reference."""

import argparse
import base64
import filecmp
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib


STOCK = (
    "create or replace temp table stock as select * from (values (3), (3), (7), (null), (1)) t(amount); "
    "select * from ossie_load('@fixture', rebind := map {'memory':'temp'}); "
)
HEADING = (
    " from (select [{'kind':'block', 'element_type':'heading', 'content':'Hello', 'level':1, "
    "'encoding':'text', 'attributes':map {'heading_level':'1'}, 'element_order':0}] as b)"
)


# Keep expected results here so the Iceblood test can run without DuckDB.
# Use aliases for distinct fields in the CLI's object-per-row JSON output.
CASES = {
    "duckdb_object_storage": [
        ("select * from duckdb_objfs_cache_stats()", []),
        ("select * from duckdb_objfs_io_stats()", []),
    ],
    "scalarfs": [
        ("select from_data_uri(to_data_uri('café')), scalarfs_protocol('https://example.invalid/x')",
         [["café", None]]),
    ],
    "duck_tails": [
        ("select (text_diff_stats('one' || chr(10), 'two' || chr(10))).lines_added", [[1]]),
        ("select diff_text('one', 'two')", [["-one\n+two\n"]]),
    ],
    "zim": [
        ("select zim_check('@fixture')", [[False]]),
    ],
    "bigquery": [
        ("select count(*) from bigquery_clear_cache()", [[1]]),
    ],
    "clickhouse_scanner": [
        ("select * from clickhouse_type_mapping('UInt64')", [["UBIGINT", "c", False, True, True]]),
        ("select clickhouse_client_version()", [["2.6.2"]]),
    ],
    "databricks": [
        ("select databricks_type_mapping('DECIMAL(10,2)')", [["DECIMAL(10,2)"]]),
    ],
    "mssql": [
        ("select mssql_version()", [["0.3.0"]]),
        ("select count(*) from mssql_pool_stats()", [[0]]),
    ],
    "oracle_scanner": [
        ("select oracle_scanner_version(),oracle_scanner_io_deadline_version()", [["0.9.1", 1]]),
    ],
    "curl_httpfs": [
        ("select curl_httpfs_http_util_name()", [["MultiCurl"]]),
        # This scans the host's TCP sockets, which can include unrelated loopback clients.
        ('select * from curl_httpfs_get_tcp_connection() where coalesce("IP", \'\') = \'\' '
         'or coalesce("TCP connection number", 0) <= 0', []),
    ],
    "keboola": [
        ("select keboola_version()", [["0.1.10"]]),
    ],
    "snowflake": [
        ("select snowflake_version()", [["Snowflake Extension v0.7.0"]]),
    ],
    "mongo": [
        ("select count(*) from mongo_clear_cache()", [[1]]),
    ],
    "bharatdb": [
        ("select अनुवाद('चुनो 42')", [["SELECT 42"]]),
    ],
    **{name: [("select anofox_contract_version()", [["1"]])]
       for name in ("anofox_decide", "anofox_visualization", "anofox_tabfm")},
    "timestral": [
        ("select (timestral_version()).onnxruntime", [["1.29.0"]]),
    ],
    "llm": [
        ("select llm_hash('a','b')", [["95873c31fc9446bfbe07b17b366af933"]]),
    ],
    "query_condition_cache": [
        ("create temp table t as select i from range(6145) r(i); "
         "select * from condition_cache_build('t','i=4096'); "
         "select * from condition_cache_info('t','i=4096')", [[1, 1, 1, 4]]),
        ("create or replace temp table t as select i from range(6145) r(i); "
         "select * from condition_cache_build('t','i=4096'); update t set i=4096 where i=0; "
         "select count(*) from t where i=4096", [[2]]),
        ("select condition_cache_reset_stats(); select hit_count, access_count from condition_cache_stats()", [[0, 0]]),
    ],
    "duckir": [
        ("select (duckir_vss_encode_query('[1,0]') <=> [0,1]::float[2])::int as a, "
         "([1,0]::float[2] <-> duckir_vss_encode_query('[1,0]'))::int as b", [[1, 0]]),
        ("select hex(duckir_vss_encode_query('[1,2]'))", [["0000803F00000040"]]),
        ("select i, hex(duckir_vss_encode_query('[' || v || ']')) as encoded "
         "from (values (1,'1.25,-2.5'), (2,null), (3,'0.0,10')) t(i,v) order by i",
         [[1, "0000A03F000020C0"], [2, None], [3, "0000000000002041"]]),
        ("select * from duckir_vss_index_info()", []),
        ("create table embeddings (id int, v float[2]); "
         "create index e on embeddings using duckir_vss(v) with (metric='cosine'); "
         "insert into embeddings values (1,[1,0]),(2,[0,1]),(3,[1,1]); "
         "select id from embeddings order by array_cosine_distance(v,[1,0]::float[2]) limit 1", [[1]]),
    ],
    "cache_httpfs": [
        ("select * from cache_httpfs_get_cache_type()", [["on_disk", "enabled", "enabled", "enabled"]]),
    ],
    "otlp": [
        ("select p.host, p.port, p.ipv6 from (select otlp_uri_parser('otlp://example.invalid:4318') as p)",
         [["example.invalid", 4318, False]]),
        ("select count(*) from otlp_server_list()", [[0]]),
    ],
    "paimon": [
        ("select snapshot_id, schema_id, commit_user, commit_kind, total_record_count, delta_record_count "
         "from paimon_snapshots('@fixture')", [[1, 0, "inventory", "APPEND", 12, 12]]),
    ],
    "zipfs": [
        ("select file_name, file_size, is_directory, is_encrypted from zip_contents('@fixture') order by file_name",
         [["beta.txt", 6, False, False], ["folder/alpha.txt", 5, False, False]]),
        ("select sum(file_size) from archive_contents('@fixture')", [[11]]),
    ],
    "geography": [
        ("select s2_cell_level('5/33120'::S2_CELL)", [[5]]),
        ("select len(['5/1'::S2_CELL, '5/3'::S2_CELL]::S2_CELL_UNION)", [[2]]),
        ("select count(*) from s2_dependencies()", [[5]]),
        ("select count(*) from s2_data_cities()", [[243]]),
        ("select s2_astext(geog) from s2_data_cities() where name = 'Vatican City'",
         [["POINT (12.4533865 41.90328219999999)"]]),
        ("select s2_astext(s2_geogfromwkb(s2_aswkb(s2_geogfromtext(wkt)))) "
         "from (values (1, 'POINT (0 1)'), (2, null), (3, 'POINT EMPTY')) t(i,wkt) order by i",
         [["POINT (0 1)"], [None], ["POINT EMPTY"]]),
    ],
    "raster": [
        ("select count(*) from RT_Drivers()", [[132]]),
        ("select (RT_Cube2ArrayDouble((((RT_Array2Cube([8,4], 'RAW', 1, 2, 1, -1) / 2) ^ 2) + 1) * 3 - 2, "
         'false))."values"[1]::int', [[49]]),
    ],
    "pdf": [
        ("select poppler_version()", [["26.01.0"]]),
        ("select page, contains(text, 'Iceblood') from read_pdf('@fixture', grain := 'page')", [[1, True]]),
        ("select count(*) from pdf_info('@fixture', detail := 'basic')", [[1]]),
    ],
    "nanoarrow": [
        ("select nanoarrow_version()", [["0.10.0-SNAPSHOT"]]),
    ],
    "psql": [
        ("set active_grammar_extensions=['psql']; with q(n) as (select 21) from q "
         "|> as s join q on s.n=q.n select s.n+q.n as x |> as t(y) |> extend t.y+1 as z |> select t.z", [[43]]),
        ("set active_grammar_extensions=['psql']; from range(6) t(i) |> select i where i>=0 tablesample 2 rows "
         "|> select count(*)", [[2]]),
        ("set active_grammar_extensions=['psql']; prepare save_result as select ? as n |> set n=2*n "
         "|> to ? (format csv, header true); execute save_result(21, '@output.csv'); "
         "select n from read_csv('@output.csv')", [[42]]),
    ],
    "tick": [
        ("set active_grammar_extensions=['tick']; select i, lower(s) in 'abc' as hit "
         "from (values (1, 'A'), (2, 'X'), (3, null)) v(i,s) order by i", [[1, True], [2, False], [3, None]]),
        ("set active_grammar_extensions=['tick']; select (timestamp '2019-12-31' + interval '1 day' in '2020') as a, "
         "case when true then '2020-01-01' else null end::timestamp not in '2021' as b, "
         "position('a' in 'cat') as pos", [[True, True, 2]]),
        ("set active_grammar_extensions=['tick']; select i, true = ts + interval '1 day' in '2020' as hit "
         "from (values (1, timestamp '2019-12-31'), (2, timestamp '2020-12-31'), (3, null)) v(i,ts) order by i",
         [[1, True], [2, False], [3, None]]),
        ("set active_grammar_extensions=['tick']; select timestamp '2020-01-01' in '2020' as a, "
         "timestamp '2021-01-01' not in '2020' as b", [[True, True]]),
        ("set active_grammar_extensions=['tick']; select id, ts in '2020-01-01;1h;1d;2' as hit "
         "from (values (1, timestamp '2019-12-31 23:59:59'), (2, timestamp '2020-01-01'), "
         "(3, timestamp '2020-01-01 01:00:00'), (4, timestamp '2020-01-02 00:59:59'), "
         "(5, timestamp '2020-01-02 01:00:00'), (6, null)) v(id,ts) order by id",
         [[1, False], [2, True], [3, False], [4, True], [5, False], [6, None]]),
    ],
    "rvbbit": [
        ("set rvbbit_transport='mock'; set rvbbit_ignore_env=true; set active_grammar_extensions=['rvbbit']; "
         "select concat('ok',cast('a' means 'b' as varchar)) means 'c'", [[False]]),
        ("set rvbbit_transport='mock'; set rvbbit_ignore_env=true; set active_grammar_extensions=['rvbbit']; "
         "select 'hello' means 'ok' as m, 'a' contradicts 'b' as c", [[False, False]]),
        ("set rvbbit_transport='mock'; set rvbbit_ignore_env=true; set active_grammar_extensions=['rvbbit']; "
         "select semantic case on 'ab'||'cd' when 'x' above 0.5 then 'yes' else 'n'||'o' end as answer", [["no"]]),
    ],
    "anofox_scenario": [
        ("set active_grammar_extensions=['scenario']; show scenarios", []),
        ("set active_grammar_extensions=['scenario']; select count(*) from (show scenarios)", [[0]]),
        ("set current_dialect='scenario'; show scenarios", []),
    ],
    "semantic_layer": [
        ("set active_grammar_extensions=['semantic_layer']; show semantic views", []),
        ("set active_grammar_extensions=['semantic_layer']; "
         "select count(*) from (show semantic views like 'x%' in schema main)", [[0]]),
        ("set active_grammar_extensions=['semantic_layer']; show semantic metrics like 'sales%'", []),
    ],
    "anofox_similarity": [
        ("set active_grammar_extensions=['similarity']; "
         "select similarity score [1,2] against [2,3] using containment as hit, "
         "similarity aas b64url 'abc' as encoded", [[0.5, "YWJj"]]),
        ("set active_grammar_extensions=['similarity']; select count(*) > 0 from (show similarity units)", [[True]]),
        ("set current_dialect='similarity'; "
         "select similarity score ['a','b'] against ['a','b'] using jaccard as score", [[1.0]]),
    ],
    "yardstick": [
        ("set active_grammar_extensions=['yardstick']; select aggregate(x) from (values (1),(2)) src(x)", [[3]]),
    ],
    # Exercise the real scalar binders and result types without opening
    # a model, remote service or cache.
    **{
        name: [
            (f"set active_grammar_extensions=['{name}']; select {prefix}_yes_no('q' given x, y) "
             "from (select 'x' as x, 'y' as y where false) t", []),
            (f"set active_grammar_extensions=['{name}']; select {prefix}_yes_no('q' given x + 1, lower(y)) "
             "from (select 1 as x, 'y' as y where false) t", []),
            (f"set active_grammar_extensions=['{name}']; select ans from "
             "(select 'x' as x where false) t decide (ask 'q' as ans given x)", []),
        ]
        for name, prefix in (("decision_tune", "decision"), ("decide_onnx", "decision"), ("decide_amox", "amox"))
    },
    "dax_sql": [
        ("set active_grammar_extensions=['dax_sql']; show semantic views", []),
        ("set active_grammar_extensions=['dax_sql']; select count(*) as n from (show semantic views)", [[0]]),
    ],
    "duckpgq": [
        ("select create_csr_vertex(7::integer, 3::bigint, 0::bigint, 1::bigint)", [[1]]),
        ("select create_csr_vertex(11::integer, 4::bigint, i, i+5) from range(4) t(i); "
         "select csrv from get_csr_v(11)", [[0], [0], [5], [6], [7], [8]]),
    ],
    "polyglot": [
        ("select polyglot_optimize('select 1+2 as n', 'duckdb')", [["SELECT 1 + 2 AS n"]]),
        ("select (polyglot_validate('select id from users', 'duckdb')).valid", [[True]]),
        ("select count(*) from polyglot_dialects()", [[34]]),
        ("select polyglot_typed_division(i-3, 2) as a, polyglot_typed_division(i::double, 2) as b "
         "from range(4) t(i) order by i", [[-1, 0.0], [-1, 0.5], [0, 1.0], [0, 1.5]]),
    ],
    "ossie": [
        ("select model, datasets, fields, metrics from ossie_load('@fixture')", [["inventory", 1, 1, 1]]),
        ("select model, spec_version, relationships from ossie_load('@fixture', validate_sources := false)",
         [["inventory", "0.2.0.dev0", 0]]),
        ("create or replace temp table stock(amount integer); "
         "select model, datasets from ossie_load('@fixture', validate_sources := true, "
         "rebind := map {'memory':'temp'})", [["inventory", 1]]),
        ("create or replace temp table stock as select * from (values (3), (7)) t(amount); "
         "select * from ossie_load('@fixture', rebind := map {'memory':'temp'}); "
         "select stock_level from ossie_query(['stock_level'])", [[10]]),
        (STOCK + 'select q."stock.amount" as amount, q.stock_level as total '
         "from ossie_query(['stock_level'], ['stock.amount']) q order by amount nulls last",
         [[1, 1], [3, 6], [7, 7], [None, None]]),
        (STOCK + "select amount, total from ossie_query(['stock_level'], ['stock.amount'], "
         "['stock.amount > 1']) as q(amount,total) where total < 7", [[3, 6]]),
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
        ("select count(*) from duck_schema_version()", [[0]]),
        ("attach ':memory:' as warehouse; create table warehouse.stock(amount integer); "
         "select target_catalog, target_schema, target_table, current_version, latest_stored_version "
         "from duck_schema_version('stock', catalog_name := 'warehouse', schema_name := 'main')",
         [["warehouse", "main", "stock", 0, 0]]),
        ("attach ':memory:' as versions; create schema versions._duck_schema; "
         "create table versions.stock(amount integer); "
         "create table versions._duck_schema.table_versions as "
         "select 'main' as target_schema, 'stock' as target_table, n as version, state as status, "
         "'CREATE TABLE stock(amount INTEGER);' as table_definition, 'initial' as description, "
         "timestamp '2023-02-01 00:00:00' as applied_at "
         "from (values (1::bigint, 'APPLIED'), (2::bigint, 'ROLLED_BACK')) t(n,state); "
         "use versions; select target_table, current_version, latest_stored_version, description "
         "from duck_schema_version('stock')", [["stock", 1, 2, "initial"]]),
    ],
    "gatekeeper": [
        ("select allowed, code from gatekeeper_validate('select sum(1)', use_default_functions := true)",
         [[True, "ok"]]),
        ("select allowed, code from gatekeeper_validate('select sum(1)', use_default_functions := false)",
         [[False, "forbidden"]]),
    ],
    "rdf": [
        ("select is_valid_r2rml('@fixture')", [[True]]),
        ("select can_call_inside_out('read_csv')", [[False]]),
    ],
    "stac": [
        ("select collection, id, stac_version, datetime from stac_read('@fixture')",
         [["inventory", "sample", "1.0.0", "2020-02-10T01:02:03Z"]]),
        ("select st_astext(geometry) as wkt, st_crs(geometry) as crs, bbox.minx, bbox.miny "
         "from stac_read('@fixture')", [["POINT (9 4)", "EPSG:4326", 9.0, 4.0]]),
    ],
    "anofox_statistics": [
        ("select round((ols_fit_agg(y::double, [x::double])).intercept, 5) "
         "from (values (1,3),(2,5),(3,7),(4,9)) t(x,y)", [[1.0]]),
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
        ("select title, content, start_line, end_line from read_markdown_sections('@fixture', "
         "content_as_varchar := true)", [["Intro", "Some text.\n", 1, 3]]),
        ("select value_to_md([1, 2])::varchar", [["[1, 2]"]]),
    ],
    "webbed": [
        ("select xml_valid('<p/>'::varchar) as plain, xml_valid(to_xml({'a':1})) as typed", [[True, True]]),
        ("select html_unescape('A &amp; B')", [["A & B"]]),
        ("select xml_extract_all_text('<p>café</p>'::varchar)", [["café"]]),
        ("select xml_extract_all_text(to_xml({'title':'café'}))", [["café"]]),
        ("select epoch_us(ts) as stamp from parse_xml('<root><row><ts>2026-05-19T11:00:00-07:00</ts></row></root>', "
         "record_element := '//row', columns := {'ts':'TIMESTAMPTZ'})", [[1779213600000000]]),
        ("select sku, qty from read_xml('@fixture', record_element := '//item') order by sku",
         [["a1", 12], ["b2", 4], ["c3", None]]),
        ("select qty, typeof(qty) as t from read_xml('@fixture', record_element := '//item', "
         "columns := {'qty':'BIGINT'}) order by qty nulls last",
         [[4, "BIGINT"], [12, "BIGINT"], [None, "BIGINT"]]),
    ],
    "panduck": [
        ("select panduck_builtin_format_for('paper.tex')", [["latex"]]),
        ("select panduck_format_for('book.epub')", [["epub"]]),
        ("select element_type, content from read_org_blocks('@fixture') order by element_order",
         [["heading", "Intro"], ["paragraph", "Some text."]]),
    ],
    "dmb": [
        ("select selector, property, value from dcs_rules('h1 { color: red; }')", [["h1", "color", "red"]]),
        ("select len(dcs_sheet('h1 { color: red; }'))", [[1]]),
        ("select s[1].extra::varchar as rule_extra, s[1].declarations[1].extra::varchar as decl_extra "
         "from (select dcs_sheet('h1 { color: red; }') as s)",
         [['{"line":1,"column":1}', '{"line":1,"column":6}']]),
        ("select dcs_format(dcs_sheet('h1 { color: red; }'))", [["h1 { color: red; }\n"]]),
        ("select i, dcs_format(css) as direct, dcs_format(dcs_sheet(css)) as parsed "
         "from (values (1,'p{color:red}'), (2,null), (3,'em{display:inline}')) t(i,css) order by i",
         [[1, "p { color: red; }\n", "p { color: red; }\n"], [2, None, None],
          [3, "em { display: inline; }\n", "em { display: inline; }\n"]]),
        ("select dcs_apply(b, 'h1{color:red}')[1].attributes['style'] as style" + HEADING, [["color: red"]]),
        ("select i, r[1].attributes['style'] as style, r[1].extra as extra from (select i, "
         "dcs_apply([{'kind':'block', 'element_type':'heading', 'content':'Hello', 'level':1, "
         "'encoding':'text', 'attributes':map {'heading_level':'1'}, 'element_order':0, 'extra':nullif(i,1)}], "
         "case when i = 0 then 'h1{color:green}' else 'h1{color:red}' end) as r from range(3) t(i)) order by i",
         [[0, "color: green", 0], [1, "color: red", None], [2, "color: red", 2]]),
        ("select dcs_select(b, 'h1')[1] as matched, len(dcs_select(b, 'p')) as skipped, "
         "dcs_explain(b, 'h1{color:red}')[1].after as style" + HEADING, [[0, 0, "color: red"]]),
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
        ("select format, priority from duck_hunt_match_command_patterns('gcc -c main.c')", [["gcc_text", 80]]),
        ("select status_badge('ERROR') as a, status_badge(1::bigint, 2::bigint) as b", [["[FAIL]", "[FAIL]"]]),
        ("select count(*) from duck_hunt_formats()", [[110]]),
        ("select ref_file, ref_line, ref_column, severity, message from read_duck_hunt_log('@fixture', 'gcc')",
         [["main.c", 8, 3, "error", "undeclared identifier"]]),
    ],
    "duck_block_utils": [
        ("select duck_block_content(duck_block_text('hello there, extension!')[1])", [["hello there, extension!"]]),
        ("select duck_blocks_to_text(duck_block_heading(3::integer, 'Probe'))", [["Probe"]]),
        ("select duck_blocks_to_match_text(duck_block_heading(3::integer, 'Probe'))", [["Probe"]]),
        ("select title from duck_blocks_toc_rows(duck_block_heading(3::integer, 'Probe'))", [["Probe"]]),
    ],
    "yaml": [
        ("""select to_yaml({'answer':42}) ->> '$.answer' as a, '{"answer":7}' ->> '$.answer' as b""", [["42", "7"]]),
        ("select yaml_valid('key: 1'::varchar) as plain, yaml_valid(to_yaml({'a':1})) as typed", [[True, True]]),
        ("select yaml_exists('answer: 42'::varchar, '$.answer'::varchar)", [[True]]),
        ("select yaml_value('title: abc'::varchar, '$.title'::varchar)", [["abc"]]),
        ("select yaml_to_json(to_yaml({'answer':42,'note':'héllo'}))::varchar",
         [['{"answer":42,"note":"héllo"}']]),
        ("select yaml_array_length(yaml_agg(i)) from range(4099) t(i)", [[4099]]),
    ],
    "read_lines": [
        ("select * from parse_lines('alpha\nbeta') order by line_number", [[1, "alpha\n", 0], [2, "beta", 6]]),
        ("select line_number, content, byte_offset, file_path = '@fixture' as same_file "
         "from read_lines('@fixture') where line_number in (1, 2, 3, 2048, 4099) order by line_number",
         [[1, "café\r\n", 0, True], [2, "\n", 7, True], [3, "測試\n", 8, True],
          [2048, "測試\n", 14323, True], [4099, "last", 28680, True]]),
        ("select line_number, content, byte_offset from read_lines('@fixture', '4098-4099', 'both') "
         "order by line_number", [[4098, "測試", 28673], [4099, "last", 28680]]),
        ("select count(*) as n, max(byte_offset) as last_offset from read_lines('@fixture*')", [[4099, 28680]]),
        ("select line_number, content from read_lines('@fixture', 2, null::boolean)", [[2, "\n"]]),
        ("select line_number, content from read_lines('@fixture', lines := [2, 4], trim := true) "
         "order by line_number", [[2, ""], [4, "測試"]]),
    ],
}


# Use the v1 adapter for stable C and supported unstable 1.x packages, v2 for unstable 2.x.
COPY_INPUT = "select * from (values (1, 'alpha'), (2, 'beta')) t(n, label)"
COPY_ROWS = [[1, "alpha"], [2, "beta"]]
FORMATS = {"orc": "orc", "qvd_next": "qvd", "read_prs": "dta"}


def file_cases(name, reader):
    fmt = FORMATS[name]
    return [
        (f"select * from {reader}('@fixture') order by 1", COPY_ROWS),
        (f"copy ({COPY_INPUT}) to '@output' (format {fmt}); "
         f"select * from {reader}('@output') order by 1", COPY_ROWS),
    ]


C_CASES = {
    "read_stat": [
        ("select count(*) from read_stat('@fixture')", [[2]]),
        ("select * from read_stat('@fixture') order by 1", COPY_ROWS),
    ],
    "zarr": [
        ("select count(*) from read_zarr('@fixture')", [[3]]),
        ("select * from read_zarr('@fixture') order by 1", [[0, 1], [1, 2], [2, 3]]),
    ],
    "eviltransform": [
        ("select round(st_x(g))::bigint as x, round(st_y(g))::bigint as y from "
         "(select st_eviltransform(st_point(10,20), 'WGS84', 'EPSG:3857') as g)", [[1113195, 2273031]]),
        ("select round(st_x(g)*1000000)::bigint as x, round(st_y(g)*1000000)::bigint as y from "
         "(select st_eviltransform(st_point(116.4,39.9), 'WGS84', 'GCJ02') as g)", [[116406243, 39901404]]),
        ("select st_eviltransform(null::geometry, 'GCJ02', 'WGS84') is null", [[True]]),
    ],
    "ducknng": [
        ("select count(*) from ducknng_list_sockets()", [[0]]),
        ("set global ducknng.csv_max_columns = 23; select current_setting('ducknng.csv_max_columns')", [[23]]),
        ("set global ducknng.csv_max_columns = 23; reset global ducknng.csv_max_columns; "
         "select current_setting('ducknng.csv_max_columns')", [[1024]]),
    ],
    "tantivy": [
        ("select tantivy_version() as version, current_setting('tantivy_default_language') as lang, "
         "current_setting('tantivy_default_top_k') as top_k", [["tantivy v0.24.2, index_format v7", "english", 10]]),
        ("set tantivy_default_top_k = 17; select current_setting('tantivy_default_top_k')", [[17]]),
        ("select count(*) from tantivy_list()", [[0]]),
    ],
    "ml": [
        ("select ml_metrics('[1,2,3]','[1,3,4]')",
         [['{"mae":0.6666666666666666,"mse":0.6666666666666666,"r2":0.0,"rmse":0.816496580927726,"task":"regression"}']]),
        ("select (select count(*) from ml_list_models()) as models, "
         "(select count(*) from duckdb_constraints() where schema_name='duckdb_ml' and constraint_type='FOREIGN KEY') as fks, "
         "(select count(*) from duckdb_indexes() where schema_name='duckdb_ml' and index_name='idx_deployments_model_name') as idx",
         [[0, 5, 1]]),
        ("insert into duckdb_ml.experiments(id,name) values (3,'test'); "
         "insert into duckdb_ml.runs(id,experiment_id,run_name) values (4,3,'baseline'); "
         "insert into duckdb_ml.metrics(id,run_id,key,value) values (6,4,'err',1.25); "
         "select e.name, r.run_name, r.model_id, m.value from duckdb_ml.experiments e "
         "join duckdb_ml.runs r on r.experiment_id=e.id join duckdb_ml.metrics m on m.run_id=r.id",
         [["test", "baseline", None, 1.25]]),
    ],
    "duckdb_geoip_rs": [
        ("select i, geoip_asn_num(ip) as asn, geoip_asn_org(ip) as org from "
         "(values (1,'10.0.0.1'), (2,'192.0.2.1'), (3,null)) t(i,ip) order by i",
         [[1, 64496, "Example Networks"], [2, None, ""], [3, None, None]]),
    ],
    "units": [
        ("select unit_convert(1::double, 'kW.h', 'J')::bigint as joules, "
         "unit_convert_delta(10::double, 'Cel', '[degF]')::bigint as delta", [[3600000, 18]]),
        ("select unit_valid(u) from (values (1,'kg/m3'), (2,'xyzzz'), (3,null)) t(i,u) order by i",
         [[True], [False], [None]]),
        ("select unit_convert(1::double, 'kW.h' collate nocase, 'J' collate noaccent)::bigint as joules, "
         "unit_dimension('kg' collate nocase) as dimension, unit_dimension('kg' collate nocase) = 'm' as folded",
         [[3600000, "M", False]]),
    ],
    "drain3": [
        ("select drain_render('user <*> logged in from <IP>', ['bob', '10.0.0.1'])",
         [["user bob logged in from 10.0.0.1"]]),
        ("select a[1] as who, a[2] as ip from (select "
         "drain_params('user <*> logged in from <IP>', 'user bob logged in from 10.0.0.1') as a)",
         [["bob", "10.0.0.1"]]),
        ("select c[1].size as n, c[1].template as message from "
         "(select drain_clusters(drain_train(msg)) as c from (values ('line a'), ('line a')) t(msg))",
         [[2, "line a"]]),
    ],
    "orc": file_cases("orc", "read_orc") + [
        ("select * from '@fixture' order by 1", COPY_ROWS),
    ],
    "qvd_next": file_cases("qvd_next", "read_qvd") + [
        # QVD exposes integer symbols as BIGINT. Test both direct and narrowed reads.
        (f"create temp table stock_{kind}(n {kind}, label varchar); copy stock_{kind} from '@fixture' (format qvd); "
         f"select n, label from stock_{kind} order by n", COPY_ROWS) for kind in ("bigint", "integer")
    ],
    "read_prs": file_cases("read_prs", "read_prs") + [
        # Arrow Utf8View stores strings longer than 12 bytes out of line.
        ("copy (select * from (values (1, 'short'), (2, 'a long label for arrow'), (3, null)) t(n, label)) "
         "to '@output.long.dta' (format dta); "
         "select * from read_prs('@output.long.dta', missing_string_as_null := true) order by n",
         [[1, "short"], [2, "a long label for arrow"], [3, None]]),
    ],
}


# Keep these separate so we can compare the original probe set across adapter changes.
EXTRA_CASES = {
    "aixchess": [
        ("select eval_to_centipawns('1.25')", [[1]]),
        ("select eval_to_centipawns(125::smallint)", [[125]]),
    ],
    "mpduck": [
        ("select count(*) from read_mpfile('@fixture')", [[2]]),
        ("select * from read_mpfile('@fixture') order by name", [["Alice", 2], ["Bob", 3]]),
        ("select name, amount, src = '@fixture' as source_matches "
         "from read_mpfile('@fixture', filename := 'src') order by name", [["Alice", 2, True], ["Bob", 3, True]]),
    ],
    "dqtest": [("select count(*) from dq_init()", [[1]])],
    "filesystem_metadata": [("select count(*) from fs_metadata_schema_version()", [[1]])],
    "table_inspector": [("select count(*) from inspect_database()", [[0]])],
    "erpl_odata": [("select count(*) from odp_odata_list_subscriptions()", [[0]])],
    "dryrun": [
        ("copy (select * from range(10)) to '@fixture' (format parquet); "
         "select count(*) from dryrun('select * from read_parquet(''@fixture'')')", [[1]]),
    ],
    "quack_tunnel": [
        ("select count(*) from tunnels()", [[0]]),
    ],
    "quackapi": [
        ("select (select count(*) from quackapi_groups()) as groups_n, "
         "(select count(*) from quackapi_middlewares()) as middleware_n, "
         "current_setting('quackapi_max_pending_requests')>0 as enabled", [[0, 0, True]]),
    ],
    "marc21": [
        ("select marc_isbn13('0-306-40615-2'), marc_issn('0378-5955')", [["9780306406157", "0378-5955"]]),
    ],
    "genzql": [
        ("set current_dialect='genzql_unc'; slay 40+2", [[42]]),
        # Engine min/max and any_value, then core_functions' avg and arg_min/max.
        ("select goat(i) as high, flop(i) as low, hot_take(i) as picked, mid(i)::bigint as mean, "
         "goated(s,i) as winner, flopped(s,i) as loser, w(i>1)::bigint as wins "
         "from (values (NULL,'x'),(2,'b'),(-1,'a'),(5,'c')) t(i,s)", [[5, -1, 2, 2, "c", "a", 2]]),
        ("select goat(i,2)[1] as a, goat(i,2)[2] as b, flop(i,2)[1] as c, flop(i,2)[2] as d "
         "from (values ('bbb'),('a'),('ccc'),(NULL)) t(i)", [["ccc", "bbb", "a", "bbb"]]),
        ("select goat(i) as high, flop(i) as low, goat(i,1)[1] as top_one, hot_take(i) as picked "
         "from (values (NULL::int)) t(i)", [[None, None, None, None]]),
        # Collated bindings use arg_max under either copied name in DuckDB 2.0.
        ("select goat(i)::varchar as a, flop(i)::varchar as b, flop(i,2)[2]::varchar as c "
         "from (values ('01'::bit),('1'::bit),('10'::bit),('0'::bit)) t(i)", [["10", "10", "1"]]),
        ("select goat(i) as high, min(i) as low, (select count(*) from duckdb_functions() "
         "where function_name in ('goat','flop') and function_type='aggregate' and extension_name='genzql') as owned "
         "from range(5000) t(i)", [[4999, 0, 4]]),
    ],
    "nanoarrow": [
        (f"copy (select i, case when i=2301 then null else 'a long label for arrow' end as label "
         f"from range(5001) t(i) order by i) to '@output.{fmt}' (format {fmt}); "
         f"select count(*) as n, count(label) as labels, sum(i) as total, min(label) as first_label "
         f"from read_arrow('@output.{fmt}')", [[5001, 5000, 12502500, "a long label for arrow"]])
        for fmt in ("arrow", "arrows")
    ],
    "zim": [
        ("copy (select 'index.html' as path, 'hello' as content) to '@output.zim' (format zim); "
         "select zim_check('@output.zim') as valid", [[True]]),
    ],
    "drain3": [
        ("create temp table logs as select * from (values ('GET 42'), ('GET 43')) l(msg); "
         # The shell prints nested columns as text. Compare the typed list as JSON on both engines.
         "select msg, cluster_id, template, to_json(params)::varchar as params from drain_parse('logs','msg') order by msg",
         [["GET 42", 1, "GET <*>", '["42"]'], ["GET 43", 1, "GET <*>", '["43"]']]),
        ("select a[1].template as first_message, b[1].template as last_message from "
         "(select drain_clusters(drain_train(msg order by i)) as a, "
         "drain_clusters(drain_train(msg order by i desc)) as b "
         "from (values (2, 'session was closed'), (1, 'connection opened')) t(i,msg))",
         [["connection opened", "session was closed"]]),
    ],
    "yaml": [
        ("select yaml_build_object('x',42,'ok',true)::varchar", [["{x: 42, ok: true}"]]),
    ],
    "zipfs": [
        ("create secret zip_list (type zip, passwords ['first','second'], scope 'archive://@fixture'); "
         "select name from which_secret('archive://@fixture', 'zip')", [["zip_list"]]),
    ],
    "h5db": [
        ("select (h5_attr('key', 42)).default_value", [[42]]),
        ("select (h5_alias('a', 'b')).definition", [["b"]]),
    ],
    "finance": [
        ("select fin_yearfrac(date '2025-01-01', date '2026-01-01', 'ACT/365')", [[1.0]]),
        ("select fin_business_days_between(date '2025-11-03', date '2025-11-07', 'NYSE')", [[4]]),
        ("select fin_yearfrac('2025-01-01', '2026-01-01', 'ACT/365')", [[1.0]]),
        ("select fin_yearfrac(timestamp '1969-12-31 23:59:59', timestamp '1970-12-31', 'ACT/365')", [[1.0]]),
        ("select fin_xirr([-100.0,110.0], [date '2025-01-01', date '2026-01-01'], 0.1)", [[0.1]]),
    ],
    "webbed": [
        ("select xml_extract_text('<a>x</a>'::varchar, '//a')[1]", [["x"]]),
        ("select xml_extract_elements('<a>x</a>'::varchar, '//a')[1]::varchar", [["<a>x</a>"]]),
        ("select len(xml_extract_attributes('<hello id=\"1\"/>'::varchar,'//hello'::varchar))", [[1]]),
    ],
    "gcs": [
        ("select current_setting('gcs_enable_metadata_cache') as enabled, "
         "current_setting('gcs_max_metadata_cache_entries') as entries", [[True, 10000]]),
        ("set gcs_transfer_concurrency = 12; select current_setting('gcs_transfer_concurrency')", [[12]]),
        ("set gcs_transfer_concurrency = 12; reset gcs_transfer_concurrency; "
         "select current_setting('gcs_transfer_concurrency')", [[5]]),
    ],
    "duck_lineage": [
        ("select current_setting('duck_lineage_namespace') as ns, "
         "current_setting('duck_lineage_max_retries') as retries", [["duckdb", 3]]),
        ("set duck_lineage_namespace = 'local'; select current_setting('duck_lineage_namespace')", [["local"]]),
        ("set duck_lineage_namespace = 'local'; reset duck_lineage_namespace; "
         "select current_setting('duck_lineage_namespace')", [["duckdb"]]),
    ],
    "duckdb_delta_sharing": [
        ("select current_setting('delta_sharing_max_pages') as pages, "
         "current_setting('delta_sharing_query_telemetry_enabled') as telemetry", [[1000, False]]),
        ("set delta_sharing_max_pages = 17; select current_setting('delta_sharing_max_pages')", [[17]]),
    ],
    "prql": [
        ("from x = [{a=2}, {a=3}] | aggregate {s = sum a}", [[5]]),
    ],
    "sitting_duck": [
        ("select detect_language('hello.py') as py, detect_language('hello.rs') as rs", [["python", "rust"]]),
        ("select type, name from parse_ast('x = 42', 'python') where name = 'x' order by node_id",
         [["assignment", "x"], ["identifier", "x"]]),
    ],
    "agent_runs": [
        ("select sku from read_xml_records('@fixture', record_element := '/catalog/book') order by sku",
         [["A1"], ["B2"]]),
        ("select current_setting('agent_runs_failure_cleanup')", [[True]]),
    ],
    "delta_export": [
        # This package queries the DuckLake metadata tables on a private connection.
        # An empty source table exercises export planning without writing any Delta files.
        ("attach ':memory:' as __ducklake_metadata_memory; use __ducklake_metadata_memory; "
         "create table ducklake_metadata(key varchar, value varchar); "
         "create table ducklake_schema(schema_id bigint, schema_name varchar, schema_uuid varchar, "
         "path varchar, path_is_relative boolean, end_snapshot bigint); "
         "create table ducklake_table(schema_id bigint, table_id bigint, table_name varchar, "
         "table_uuid varchar, path varchar, path_is_relative boolean, end_snapshot bigint); "
         "create table ducklake_snapshot(snapshot_id bigint); "
         "create table ducklake_snapshot_changes(snapshot_id bigint, changes_made varchar); "
         "create table ducklake_data_file(table_id bigint, data_file_id bigint, begin_snapshot bigint, "
         "end_snapshot bigint, path varchar, path_is_relative boolean, record_count bigint, file_size_bytes bigint); "
         "create table ducklake_column(column_order bigint, nulls_allowed boolean, table_id bigint, "
         "column_id bigint, column_name varchar, column_type varchar, parent_column bigint, "
         "begin_snapshot bigint, end_snapshot bigint); "
         "create table ducklake_file_column_stats(data_file_id bigint, column_id bigint, value_count bigint, "
         "min_value varchar, max_value varchar, null_count bigint); "
         "create table ducklake_delete_file(table_id bigint, data_file_id bigint, path varchar, "
         "path_is_relative boolean, begin_snapshot bigint, end_snapshot bigint); "
         "insert into ducklake_schema values (1, 'inventory', 'schema', null, true, null); "
         "insert into ducklake_table values (1, 2, 'stock', 'table', null, true, null); "
         "select table_name, status, data_snapshot from delta_export()", [["inventory.stock", "no_data_files", None]]),
    ],
    "evalexpr_rhai": [
        ("select union_tag(r)::varchar as tag, union_extract(r, 'ok')::varchar as value "
         "from (select evalexpr_rhai('6 * 7') r)", [["ok", "42"]]),
    ],
    "lindel": [
        ("select morton_encode([1,2]::integer[2])::varchar as pair, "
         "morton_encode(1::integer, 2::integer)::varchar as separate",
         [["13835058055282163718", "13835058055282163718"]]),
    ],
    # The alias forwards to nanoarrow. This is a dependency check only.
    "arrow": CASES["nanoarrow"],
    # Bind both signatures without calling the volatile GUI function.
    "file_dialog": [
        ("select choose_file() limit 0", []),
        ("select choose_file('*.txt') limit 0", []),
    ],
}


def probes(name):
    return CASES.get(name, []) + C_CASES.get(name, []) + EXTRA_CASES.get(name, [])


# zlib-compressed outputs from the COPY_INPUT statements above. Keep direct reads
# independent of COPY support in Iceblood and of DuckDB availability at test time.
FILE_DATA = {
    "orc": (
        "eNrzD3JmZ2BwY1QRZmBIzCnISExKLUkEi4R4MjBwsXEwCjBKsIFpJgkeIM0EpNmEmDgYgJgJhCsZGDiYBZykuIAkg4SEgroG"
        "k5IUB48QEyOTFEdyfk5pbl68AZxlqMTEwQzE7AZMHv+BgJ/DXoBVoqFBQImJgUeDwQAs1vSFmdk/yFkaAOqEHUU="
    ),
    "qvd": (
        "eNrtVF9r2zAQd7Y+DfYdjNlr5zhlYwXFhayYwYbDFoc+y/YlEchSkOTS7NNPOie24oat9Hkvtn5/dNadzkfunhoePoLSTIp5"
        "lHycRiGIStZMbOfRusiuv0ShNlTUlEsB8+gAOrpL378jPx/rgpYcvgGtQVkmDC23aBmvc5l+mn6+vSXxQKD+VQE1Ut3LKiWx"
        "BwYR1qYqWAMnvcdoWclWVTA2XmI9e8b4M7PPjawr9hvS68R3ItXZDD0L5kM0YElyaiET+9aQeCBQzxjwWuMa61Uj4dUQeSRx"
        "kyDxAHp9wcxys9Fg0imJB+DrD6w2uzRBuVt7KtXdRqoHNm+bElQmVUOHSC6jwx7Sdf49Xz7kNh2HPFXcQ+Vi4dvj1xqKnWyd"
        "dFp6atYYWz339EgXgcSjOLjTftYPQOKLZyW5XG5Wh6aUXKcza/Jg7xnKNq7ZDxBbVzErHZe9VNCt9g+1Msr+HukH0TagWOX6"
        "AIkLFiYMbEE9s7jG6IO6/+RCI7ygPTgtgf+jRZL/LfKaFkn+0iM3L+8RA0/mFbd/vFN9HI2y2SvQbka7weghlH9BJVW9OJhu"
        "UtkbHTHocsl2fJ/7CaJ+THZ2c5b3KeeZlzKe+Hz4B5NJEASTN/ZxRfl+R4OrEgwNgrd/ACRczZs="
    ),
    "dta": (
        "eNrtVTtOAzEQ3URAaLgAfeiCSRek0VSIJigNB1jNJgO7kjdZ2QNSDsFluAs3oOYASAjstTcLS5cmSGSa53lj+Y2ef2CFhNKF"
        "EELOtGCDYFgzWcbxeAKqSSBbC6+Mn3Bzew2qTWGK/QTUFGHmBiFAzRA0ZazRJ2EEUpTs9MoKHdcmoBrlklwpxlPE417AUcSr"
        "qJFGfI14chDw+SjgS8S3iB8RTwcBzwZNq14VHskUlGlOZV2xxffPQ1fpkH7SklzbuEx2HLWju2ygNieYAXZlRBdWsCltCLhb"
        "mZLE4nByfnG/jc5wdGm3bLDRdtumHzitLUtDy8m/D79/XVfaS1Cze5v28ReO6c8zCfOcDM2FjXtgirkj1C9m4f407JGucupn"
        "LOSWqSmwYvwSKuK3K+DZTtp+jV+zLafy"
    ),
}


def asn_fixture(folder):
    # MaxMind DB with one 24-bit node. The lower half of IPv4 resolves to
    # ASN 64496, the upper half has no record. No public IP database needed.
    def string(text):
        n = len(text)
        header = bytes([0x40 + n]) if n < 29 else bytes([0x5d, n - 29])
        return header + text.encode("ascii")

    def mapping(entries):
        return bytes([0xe0 + len(entries)]) + b"".join(string(k) + v for k, v in entries.items())

    record = mapping({"autonomous_system_number": b"\xc2\xfb\xf0",
                      "autonomous_system_organization": string("Example Networks")})
    metadata = mapping({"binary_format_major_version": b"\xa1\x02", "binary_format_minor_version": b"\xa1\x00",
                        "build_epoch": b"\x01\x02\x01", "database_type": string("GeoLite2-ASN"),
                        "description": mapping({"en": string("Test")}), "ip_version": b"\xa1\x04",
                        "languages": b"\x01\x04" + string("en"), "node_count": b"\xc1\x01", "record_size": b"\xa1\x18"})
    tree = b"\0\0\x11\0\0\x01" + bytes(16)
    Path(folder, "GeoLite2-ASN.mmdb").write_bytes(tree + record + b"\xab\xcd\xefMaxMind.com" + metadata)


def pdf_fixture():
    # One text page. Offsets in the cross-reference table count ASCII bytes.
    text = "BT /F1 12 Tf 24 72 Td (Iceblood) Tj ET"
    objects = [
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 144 144] "
        "/Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        f"<< /Length {len(text)} >>\nstream\n{text}\nendstream",
    ]
    pdf = "%PDF-1.4\n"
    size = len(objects) + 1
    xref = f"xref\n0 {size}\n0000000000 65535 f \n"
    for i, obj in enumerate(objects, 1):
        xref += f"{len(pdf):010d} 00000 n \n"
        pdf += f"{i} 0 obj\n{obj}\nendobj\n"
    return pdf + xref + f"trailer\n<< /Size {size} /Root 1 0 R >>\nstartxref\n{len(pdf)}\n%%EOF\n"


FIXTURES = {
    "mpduck": ("sample.mp", "!,name,amount\n*,Alice,2\n*,Bob,3\n"),
    "pdf": ("page.pdf", pdf_fixture()),
    "agent_runs": ("catalog.xml", "<catalog><book><sku>B2</sku></book><book><sku>A1</sku></book></catalog>"),
    "zim": ("invalid.zim", "invalid ZIM"),
    "webbed": ("inventory.xml", """
        <inventory>
          <item><sku>b2</sku><qty>4</qty></item>
          <item><sku>a1</sku><qty>12</qty></item>
          <item><sku>c3</sku></item>
        </inventory>
    """),
    "markdown": ("intro.md", "# Intro\n\nSome text.\n"),
    "panduck": ("intro.org", "* Intro\n\nSome text.\n"),
    "duck_hunt": ("sample.log", "main.c:8:3: error: undeclared identifier\n"),
    "read_lines": ("lines.txt", "café\r\n\n" + "測試\n" * 4096 + "last"),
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
    # STAC 0.5.0 reads integer point ordinates as zero. Use JSON floating-point numbers.
    "stac": ("item.json", """
        {"stac_extensions":[],"collection":"inventory","stac_version":"1.0.0","type":"Feature",
         "id":"sample","geometry":{"type":"Point","coordinates":[9.0,4.0]},"bbox":[9,4,9,4],
         "properties":{"datetime":"2020-02-10T01:02:03Z"},"links":[],"assets":{}}
    """),
}


def queries(name, folder):
    cases = probes(name)
    if not cases:
        raise ValueError(f"no SQL probe for {name}")
    if name in FORMATS:
        fmt = FORMATS[name]
        fixture = Path(folder, "input." + fmt).resolve()
        fixture.write_bytes(zlib.decompress(base64.b64decode(FILE_DATA[fmt])))
        output = fixture.with_name("output." + fmt)
        return [(sql.replace("@fixture", str(fixture).replace("'", "''"))
                    .replace("@output", str(output).replace("'", "''")), rows) for sql, rows in cases]
    if name == "read_stat":
        fixture = Path(folder, "input.dta").resolve()
        fixture.write_bytes(zlib.decompress(base64.b64decode(FILE_DATA["dta"])))
    elif name == "zarr":
        fixture = Path(folder, "sample.zarr").resolve()
        array = fixture / "items"
        array.mkdir(parents=True, exist_ok=True)
        metadata = {
            ".zgroup": {"zarr_format": 2}, ".zattrs": {},
            "items/.zattrs": {"_ARRAY_DIMENSIONS": ["row"]},
            "items/.zarray": {"zarr_format": 2, "shape": [3], "chunks": [3], "dtype": "<i4",
                              "compressor": None, "fill_value": 0, "order": "C", "filters": None},
        }
        for key, value in metadata.items():
            (fixture / key).write_text(json.dumps(value))
        (fixture / ".zmetadata").write_text(json.dumps({"zarr_consolidated_format": 1, "metadata": metadata}))
        (array / "0").write_bytes(struct.pack("<iii", 1, 2, 3))
    elif name == "dryrun":
        fixture = Path(folder, "input.parquet").resolve()
    elif name in C_CASES:
        if name == "duckdb_geoip_rs":
            asn_fixture(folder)
        return cases
    elif name in ("nanoarrow", "zim", "psql"):
        output = str(Path(folder, "output").resolve()).replace("'", "''")
        return [(sql.replace("@output", output), rows) for sql, rows in cases]
    elif name == "zipfs":
        fixture = Path(folder, "files.zip").resolve()
        with zipfile.ZipFile(fixture, "w") as archive:
            archive.writestr("folder/alpha.txt", "hello")
            archive.writestr("beta.txt", "world!")
    elif name == "paimon":
        fixture = Path(folder, "inventory.db", "stock").resolve()
        (fixture / "schema").mkdir(parents=True)
        (fixture / "snapshot").mkdir()
        (fixture / "schema/schema-0").write_text(json.dumps({
            "version": 3, "id": 0, "fields": [{"id": 0, "name": "qty", "type": "INT"}], "highestFieldId": 0,
            "partitionKeys": [], "primaryKeys": [], "options": {"bucket": "-1"}, "timeMillis": 1700000000000,
        }))
        (fixture / "snapshot/snapshot-1").write_text(json.dumps({
            "version": 3, "id": 1, "schemaId": 0, "baseManifestList": "manifest-list-0001",
            "deltaManifestList": "manifest-list-0002", "commitUser": "inventory", "commitIdentifier": 1,
            "commitKind": "APPEND", "timeMillis": 1700000000000, "totalRecordCount": 12, "deltaRecordCount": 12,
        }))
    elif name in FIXTURES:
        filename, contents = FIXTURES[name]
        fixture = Path(folder, filename).resolve()
        fixture.write_text(contents, encoding="utf8")
    else:
        return cases
    return [(sql.replace("@fixture", str(fixture).replace("'", "''")), rows) for sql, rows in cases]


def reference(path, directory, *dependencies):
    # Run in a separate process. LOAD by absolute path assumes a core signature in DuckDB 2.0.1.
    import duckdb

    sql_queries = json.load(sys.stdin)
    if not probes(path.stem):
        raise ValueError(path.stem)
    persistent = path.stem in ("table_inspector", "erpl_odata")
    with tempfile.TemporaryDirectory() as scratch, duckdb.connect(
            database=str(Path(scratch, "test.db")) if persistent else ":memory:",
            config={"extension_directory": directory, "threads": 1,
                    "autoinstall_known_extensions": False, "autoload_known_extensions": False}) as db:
        if duckdb.__version__.startswith("1."):
            # A signed direct LOAD has no install_path in DuckDB 1.x.
            for package in (*dependencies, path):
                db.execute("load '" + str(package.resolve()).replace("'", "''") + "'")
            installed_packages = ()
        else:
            repo = path.parent.name if path.parent.name in ("query.farm", "query_farm") else "community"
            for package in dependencies:
                if package.stem == "duck_schema":
                    db.execute("load duck_schema from community")
                if package.stem == "spatial":
                    db.execute("load spatial")
            db.execute(f'load "{path.stem}" from {repo}')
            installed_packages = (path, *dependencies)
        for package in installed_packages:
            installed, = db.execute("select install_path from duckdb_extensions() "
                                    "where extension_name = ? and loaded", [package.stem]).fetchone()
            if not filecmp.cmp(package, installed, shallow=False):
                raise AssertionError(f"{package} differs from {installed}")
        def execute(sql):
            # DuckDB parses a whole batch before SET current_dialect takes effect.
            setting, sep, rest = sql.partition(";")
            if sep and setting.lower().startswith("set current_dialect="):
                db.execute(setting)
                sql = rest
            return db.execute(sql).fetchall()

        print(json.dumps([execute(sql) for sql in sql_queries]))


def last_result(output):
    # The CLI emits one array per result. DuckDB's execute().fetchall() returns the last.
    decoder = json.JSONDecoder()
    while True:
        rows, end = decoder.raw_decode(output)
        output = output[end:].lstrip()
        if not output:
            return [list(row.values()) for row in rows]


def run(args, path, folder):
    name = path.stem
    cases = queries(name, folder)

    def isolated_cases(subdir):
        # A missing COPY output must not be masked by a file from another process.
        if name not in FORMATS and name not in ("nanoarrow", "zim", "psql", "dryrun"):
            return cases
        directory = Path(folder, subdir)
        directory.mkdir()
        return queries(name, directory)

    env = os.environ.copy()
    if name == "duckdb_geoip_rs":
        env["MAXMIND_MMDB_DIR"] = str(Path(folder).resolve())
    results = {"name": name, "matched": 0, "total": len(cases), "errors": []}
    counter = {"arrow": "dependency_matched", "file_dialog": "binding_matched"}.get(name, "matched")
    results[counter] = 0
    dependencies = []
    if name == "arrow":
        if not args.cpp or not args.nanoarrow or args.nanoarrow.stem != "nanoarrow":
            raise ValueError("arrow needs --cpp and --nanoarrow pointing to the nanoarrow package")
        dependencies = [args.nanoarrow.absolute()]
    core = {"duckdb_delta_sharing": "parquet", "genzql": "core_functions", "marc21": "core_functions",
            "eviltransform": "spatial", "filesystem_metadata": "duck_schema"}.get(name)
    if core:
        package = getattr(args, core)
        if not package or package.stem != core:
            raise ValueError(f"{name} needs --{core.replace('_', '-')} pointing to the matching core package")
        # DuckDB links parquet and core_functions. Spatial has a signed install path.
        if core == "duck_schema":
            dependencies = [package.absolute()]
        if core == "spatial":
            if not args.cpp:
                raise ValueError(f"{name} needs --cpp for spatial")
            dependencies = [package.absolute()]
    if args.reference:
        data = subprocess.check_output([args.reference, "-B", __file__, "--oracle", str(path),
                                        str(args.extension_directory), *dependencies], text=True, timeout=30,
                                       input=json.dumps([sql for sql, _ in isolated_cases("oracle")]), env=env)
        expected = json.loads(data)
    else:
        expected = [rows for _, rows in cases]
    cli = [args.iceblood, "--no-init", "--workers", "2", "--mode", "json"]
    if name in ("duckir", "table_inspector", "erpl_odata"):
        cli += ["--folder", str(folder)]
    command = [*cli, "--extension", f"{args.bridge.resolve()}={path}"]
    control_commands = {"without extension": cli}
    if core:
        # The dependency alone must not satisfy the parent extension's probes.
        bridge = args.cpp if name in C_CASES else args.bridge
        control_cli = [*cli, "--extension", f"{bridge.resolve()}={package.absolute()}"]
        dependency = subprocess.run([*control_cli, "select 1"], capture_output=True, text=True, timeout=30, env=env)
        if dependency.returncode:
            results["errors"].append([f"{core} load", dependency.returncode, dependency.stderr[-1024:]])
            return results
        control_commands[f"with {core} only"] = control_cli
        if name in C_CASES:
            command = [*control_cli, "--extension", command[-1]]
        else:
            command[-1] = f"{control_cli[-1]};{path}"
    if name == "arrow":
        plain = subprocess.run([*command, "select 1"], capture_output=True, text=True, timeout=30, env=env)
        if plain.returncode <= 0 or "extension initialization failed" not in plain.stderr:
            results["errors"].append(["expected rejection without nanoarrow", plain.returncode, plain.stderr[-1024:]])
            return results
        command[-1] = f"{args.bridge.resolve()}=adapter:{args.cpp.resolve()}={dependencies[0]};{path}"
    # A catalog reader must be supplied by its package and must not
    # silently consume a failed private query before returning rows.
    catalog_reader = name in ("duck_schema", "delta_export", "duckpgq", "table_inspector", "erpl_odata")
    controls = isolated_cases("control")
    for (sql, _), (plain_sql, _), rows in zip(cases, controls, expected, strict=True):
        try:
            if catalog_reader or name in C_CASES or name in EXTRA_CASES:
                for label, argv in control_commands.items():
                    control = subprocess.run([*argv, plain_sql], capture_output=True, text=True, timeout=30, env=env)
                    if control.returncode <= 0:
                        results["errors"].append([f"unexpected control result {label}", plain_sql, control.returncode])
                        break
                if control.returncode <= 0:
                    continue
            p = subprocess.run([*command, sql], capture_output=True, text=True, timeout=30, env=env)
            results.setdefault("partial", p.stderr.count("DuckDB partial:"))
            if p.returncode:
                results["errors"].append([sql, p.returncode, p.stderr[-1024:]])
                if p.returncode < 0 or "extension initialization failed" in p.stderr:
                    break
                continue
            if catalog_reader and "private DuckDB query execution is unsupported" in p.stderr:
                results["errors"].append([sql, "attempted private SQL"])
                continue
            actual = last_result(p.stdout)
            if json.dumps(actual) != json.dumps(rows):
                results["errors"].append([sql, {"expected": rows, "actual": actual}])
            else:
                results[counter] += 1
        except (ValueError, subprocess.TimeoutExpired) as e:
            results["errors"].append([sql, str(e)])
    if name == "read_stat":
        # The signed reader may continue after a failed open. Each bad input
        # must produce a query error in its own process, including during bind.
        truncated = Path(folder, "truncated.dta")
        truncated.write_bytes(Path(folder, "input.dta").read_bytes()[:64])
        for bad in (Path(folder, "missing.dta"), truncated):
            sql = "select * from read_stat('" + str(bad).replace("'", "''") + "')"
            p = subprocess.run([*command, sql], capture_output=True, text=True, timeout=30, env=env)
            if p.returncode != 1 or "DuckDB extension error" not in p.stderr:
                results["errors"].append([sql, p.returncode, p.stderr[-1024:]])
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("extensions", type=Path, nargs="+")
    parser.add_argument("--reference", help="Python with matching DuckDB installed")
    parser.add_argument("--extension-directory", type=Path, help="DuckDB community installation root")
    parser.add_argument("--cpp", type=Path, help="C++ adapter for C packages' dependencies")
    parser.add_argument("--nanoarrow", type=Path, help="trusted nanoarrow package for arrow")
    parser.add_argument("--parquet", type=Path, help="trusted core parquet package for duckdb_delta_sharing")
    parser.add_argument("--spatial", type=Path, help="trusted core spatial package for eviltransform")
    parser.add_argument("--duck-schema", type=Path, help="duck_schema dependency for filesystem_metadata")
    parser.add_argument("--core-functions", type=Path, help="trusted core_functions package for genzql and marc21")
    args = parser.parse_args()
    if bool(args.reference) != bool(args.extension_directory):
        parser.error("supply --reference and --extension-directory together")
    failed = False
    for path in args.extensions:
        if not probes(path.stem):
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
        reference(Path(sys.argv[2]), sys.argv[3], *map(Path, sys.argv[4:]))
    else:
        sys.exit(main())
