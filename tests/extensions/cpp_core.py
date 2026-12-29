"""Compare trusted DuckDB core packages with Iceblood in a network-isolated test environment.

Pass the matching DuckDB Python executable to --reference. Only that subprocess imports
DuckDB. Supply uncompressed packages or NAME[.duckdb_extension].gz. Include parquet for
delta, glue and iceberg, and avro for iceberg. Some packages (notably motherduck) attempt
network access during initialization, even with autoload disabled.
"""

import argparse
import filecmp
import gzip
import json
import os
from pathlib import Path
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
import zlib


DEPENDENCIES = {"delta": ("parquet",), "glue": ("parquet",), "iceberg": ("avro", "parquet")}

# For extensions providing only a parser or a filesystem,
# check the extension's settings. Never count a query that also succeeds without the adapter.
SQL = {
    "autocomplete": "select * from sql_tokenize('select x from t') order by 1",
    "avro": "select n from read_avro('@dir/one.avro')",
    "aws": "select length(duckdb_aws_session_id()) > 0",
    "azure": "select current_setting('azure_context_caching')",
    "core_functions": "select can_cast_implicitly(42, 0::bigint)",
    "delta": "select n from delta_scan('@dir/data')",
    "demo_capi": "select add_numbers_together(17::bigint, 25::bigint)",
    "ducklake": "select murmur3_32('abc')",
    "encodings": "select name, max_input_bytes, max_output_bytes from duckdb_encodings() where name = '037'",
    "excel": "select excel_text(1234.5::double, '#,##0.00')",
    "fts": "select unnest(fts_tokenize_opensearch_standard('One TWO 3')) as token",
    "glue": "select n from hive_scan('@dir/data', schema := {'n': 'INTEGER'}, format := 'parquet')",
    "httpfs": "select current_setting('httpfs_client_implementation')",
    "iceberg": "select iceberg_truncate(10::integer, 123::integer)",
    "icu": "select collate_sv('z') < collate_sv('å')",
    "inet": "select html_escape('a & b')",
    "json": "select json_deserialize_sql('@statement'::json)",
    "lance": "select n from __lance_scan('@dir/one.lance')",
    "legacy_parser": "select current_setting('enable_legacy_parser')",
    "motherduck": None,  # Only a bootstrap loader. A remote service supplies the actual extension.
    "mysql_scanner": "select count(*) from mysql_clear_cache()",
    "odbc_scanner": "select odbc_cancel_query(-1::bigint)",
    # Iceblood's built-in single-file reader also accepts a bare path.
    "parquet": "select n, label from read_single_parquet_file('@dir/data/one.parquet', utf8_validation := 'strict')",
    "postgres_scanner": """select postgres_hstore_get('"foo"=>"bar"', 'foo')""",
    "quack": "select (quack_uri_parser('quack://127.0.0.1:4567', false)).port",
    "sirius": "select driver_found from sirius_status()",
    "spatial": "select st_area(st_geomfromtext('POLYGON ((0 0, 3 0, 3 2, 0 2, 0 0))'))::bigint",
    "sqlite_scanner": "select n from sqlite_scan('@dir/one.sqlite', 'inventory')",
    "sqlsmith": "select count(*) from reduce_sql_statement('select a,b from t')",
    "tpcds": "select count(*) from tpcds_queries()",
    "tpch": "select count(*) from tpch_queries()",
    "ui": "select * from ui_is_started()",
    "unity_catalog": "select * from uc_read_deletion_vector('@dir/one.dv', content_offset := 0::bigint, "
                     "content_size := 42::bigint)",
    "vortex": "select n from read_vortex('@dir/one.vortex')",
    "vss": "select count(*) from pragma_hnsw_index_info()",
}


EXTRA_SQL = {
    "delta": "select data_file, have_deletes from delta_list_files('@dir/data')",
    "encodings": "select name, max_input_bytes, max_output_bytes from duckdb_encodings() "
                 "where name in ('037', 'latin-1', 'utf-8', 'utf-16') order by name",
    "glue": "select n from hive_scan('@dir/csv', schema := {'n': 'INTEGER'}, format := 'csv', header := true)",
    "iceberg": "select n, iceberg_truncate(10::integer, n) as rounded from read_avro('@dir/one.avro')",
    "spatial": "select round(st_x(st_transform(st_geomfromtext('POINT (10 0)'), "
               "'EPSG:4326', 'EPSG:3857', true)))::bigint",
    "sqlsmith": "select * from reduce_sql_statement('select a,b from t') order by 1",
}


# Keep the original SQL and EXTRA_SQL counts comparable across adapter revisions.
AZURE_SCOPES = "set session azure_read_transfer_concurrency = 11; set global azure_read_transfer_concurrency = 4; "
AZURE_VALUE = ("select current_setting('azure_read_transfer_concurrency') as concurrency, input_type, scope "
               "from duckdb_settings() where name = 'azure_read_transfer_concurrency'")
# The CLI renders nested values as text. Check the typed collections in SQL.
HTTPFS_NESTED = ("select len(current_setting('s3_url_scheme_aliases')) as aliases, "
                 "cardinality(current_setting('extra_http_headers')) as headers, "
                 "current_setting('s3_url_scheme_aliases')[2] as second_alias, "
                 "current_setting('extra_http_headers')['a'] as header_value")
MORE_SQL = {
    "spatial": (
        "select round(st_x(xy))::bigint as easting, round(st_y(xy))::bigint as northing, "
        "round(st_x(yx))::bigint as axis_x, round(st_y(yx))::bigint as axis_y from "
        "(select st_transform(st_point(10,20), 'EPSG:4326', 'EPSG:3857', always_xy := true) as xy, "
        "st_transform(st_point(10,20), 'EPSG:4326', 'EPSG:3857', always_xy := false) as yx)",
    ),
    "core_functions": (
        "select core_functions.bit_count('101'::bit) as bits, "
        "core_functions.bitstring('00010'::bit, 9::integer)::varchar as padded, "
        "core_functions.abs('-4.67'::decimal(10,2))::varchar as decimal_abs, "
        "core_functions.map_extract_value(map(['a'], [12]), 'a') as map_kv, "
        "core_functions.hour(timetz '12:30:45+01') as hr, "
        "core_functions.minute(time_ns '12:30:45.987654321') as minute_value",
        "select core_functions.bin('12345678901234567890'::bignum) as positive_bits, "
        "core_functions.to_hex('-255'::bignum) as neg_hex",
        "select core_functions.sum(x)::varchar as total "
        "from (values ('-2'::bignum), ('1000000000000000000000000000'::bignum)) t(x)",
        # Require all aliases and both reduce overloads under the package
        # name. Project scalars to avoid comparing CLI list formatting.
        "select sum(core_functions.list_transform([n, null, 3], lambda x, i: coalesce(x, n) + i + k)[2]) as total, "
        "sum(len(core_functions.list_filter([n, null, 3], lambda x, i: x >= k or i = 3))) as kept, "
        "sum(core_functions.list_reduce([n, k], lambda a, x, i: a + x * i + n)) as folded, "
        "sum(core_functions.list_reduce([n, k], lambda a, x, i: a + x * i, k)) as seeded "
        "from (select n, n % 7 as k from range(4101) t(n)) q",
        "select core_functions.array_transform([2, 3], lambda x: x * x)[2] as squared, "
        "core_functions.list_apply(['x'], lambda x: x || '!')[1] as label, "
        "core_functions.array_apply([[2, 4]], lambda xs: "
        "core_functions.apply(xs, lambda x: x + len(xs)))[1][2] as nested_value, "
        "core_functions.array_filter([null, 3], lambda v: v is not null)[1] as non_null, "
        "len(core_functions.filter(null::integer[], lambda v: true)) as missing",
        "select core_functions.array_reduce(['a', 'b'], lambda a, x: a || x) as letters, "
        "core_functions.array_reduce([]::bigint[], lambda a, x: a + x, 7::bigint) as seed, "
        "core_functions.reduce([1, 2, 3], lambda a, x: a - x) as diff, "
        "core_functions.reduce([5], lambda a, x: coalesce(a, 1) + x, null::integer) as recovered",
    ),
    "sqlite_scanner": (
        "attach '@dir/one.sqlite' as store (type sqlite, read_only); "
        "select a.n from store.inventory a join store.inventory b on a.n = b.n",
    ),
    "excel": (
        "copy (select i as n, 'abc' as title from range(2051) t(i)) to '@dir/out.xlsx' "
        "(format xlsx, header true, sheet 'Sheet1'); "
        "select count(*) as rows_written, sum(n) as total from read_xlsx('@dir/out.xlsx', header=true)",
    ),
    "tpch": (
        "create temp table lineitem as select 100::double as l_extendedprice, 0.06 as l_discount, "
        "date '1994-01-02' as l_shipdate, 5 as l_quantity; pragma tpch(6)",
    ),
    "azure": (
        "set azure_context_caching = false; set azure_read_transfer_concurrency = '1.5'; "
        "select current_setting('azure_context_caching') as caching, current_setting('azure_read_buffer_size') as bytes, "
        "current_setting('azure_read_transfer_concurrency') as concurrency",
        AZURE_SCOPES + AZURE_VALUE,
        # 2.0.0 restores the default locally. 2.0.1 reveals the global setting.
        AZURE_SCOPES + "reset session azure_read_transfer_concurrency; " + AZURE_VALUE,
    ),
    "glue": (
        "select label, n from hive_scan('@dir/raw', schema := {'n': 'INTEGER', 'label': 'VARCHAR'}, "
        "format := 'csv', header := false, delim := '|', nullstr := 'NA') order by n",
        "select count(*) as items, sum(n) as total from hive_scan('@dir/batches', "
        "schema := {'n': 'INTEGER'}, format := 'csv', header := true)",
        "select n from hive_scan('@dir/absent', schema := {'n': 'INTEGER'}, format := 'csv')",
    ),
    "httpfs": (
        "set httpfs_client_implementation = 'curl'; select current_setting('httpfs_client_implementation')",
        "set global httpfs_client_implementation = 'httplib'; reset global httpfs_client_implementation; "
        "select current_setting('httpfs_client_implementation')",
        "set http_retry_backoff = 2.25; select current_setting('http_retry_backoff') as backoff, "
        "current_setting('http_retries') as retries, current_setting('s3_enable_deprecated_url_parameters') as deprecated",
        HTTPFS_NESTED,
        "set s3_url_scheme_aliases = '[a,b]'; set extra_http_headers = '{a=1}'; " + HTTPFS_NESTED,
    ),
    "legacy_parser": (
        "set enable_legacy_parser = true; select current_setting('enable_legacy_parser')",
        "set enable_legacy_parser = true; reset enable_legacy_parser; select current_setting('enable_legacy_parser')",
    ),
}

# Require evidence of the specific conversion or callback error from both engines.
# Rejections are reported separately and never count toward successful SQL probes.
REJECTIONS = {
    "core_functions": (
        ("select core_functions.list_transform(['bad'], lambda x: (x || '_element')::integer)[1]", "bad_element"),
    ),
    "glue": (
        ("select n from hive_scan('@dir/bad', schema := {'n': 'INTEGER'}, format := 'csv', header := true)",
         "notanint"),
    ),
    "httpfs": (
        ("set httpfs_client_implementation = 'CURL'", "unsupported option for httpfs_client_implementation"),
        ("set session httpfs_client_implementation = 'curl'", "global"),
        ("set s3_list_concurrency = 0", "s3_list_concurrency must be at least 1"),
    ),
}


# The v2.0.0 spatial registration predates clustering windows.
CLUSTER_SQL = (
    "select id, st_clusterdbscan(g, minpoints := 2, eps := 1) over "
    "(partition by p order by id rows between current row and current row) as density, "
    "st_clusterkmeans(g, 2) over (partition by p order by id desc) as centers "
    "from (values (2,0,st_point(1,0)), (4,0,st_point(21,0)), (3,0,st_point(20,0)), "
    "(1,0,st_point(0,0)), (5,1,st_point(1,0)), (6,1,null), "
    "(7,1,st_geomfromtext('POINT EMPTY'))) t(id,p,g) order by id",
    "select id, st_clusterdbscan(g, 0, 2) over (order by id) as density, "
    "st_clusterkmeans(g, k := 2) over (order by id) as centers from (values "
    "(1,st_geomfromtext('LINESTRING (0 0, 2 0)')), (2,st_point(1,0)), "
    "(3,st_geomfromtext('POINT M (20 0 5)')), (4,st_point(21,0))) t(id,g) order by id",
    "select count(distinct c) as clusters, sum(c) as total from "
    "(select st_clusterdbscan(st_point(i,0), 1, 2) over (order by i) as c from range(4100) t(i))",
)
CLUSTER_ERRORS = (
    ("select st_clusterkmeans(st_point(1,0), 0) over () where false", "k must be larger than 0"),
    ("select st_clusterdbscan(st_point(1,0), -1, 1) over ()", "eps must be a non-negative number"),
    ("select st_clusterkmeans(st_point(1,0), k) over () from (values (1), (2)) t(k)", "constant"),
    ("select st_clusterkmeans(st_geomfromtext('POINT M (1 0 0)'), 2) over ()", "weight"),
)


def clustering(name, version):
    return name == "spatial" and version == "2.0.1"


def rejections(name, version):
    return REJECTIONS.get(name, ()) + (CLUSTER_ERRORS if clustering(name, version) else ())


def probes(name, version=None):
    if sql := SQL[name]:
        yield sql
    if sql := EXTRA_SQL.get(name):
        yield sql
    yield from MORE_SQL.get(name, ())
    if clustering(name, version):
        yield from CLUSTER_SQL


def quote(path):
    return str(path).replace("'", "''")


def fixture(db, name, root):
    if name in ("lance", "vortex"):
        db.execute(f"copy (select 42 as n) to '{quote(root)}/one.{name}' (format {name})")
    elif name in ("parquet", "delta", "glue"):
        data = root / "data"
        data.mkdir()
        path = data / "one.parquet"
        columns = "42 as n, 'é' as label" if name == "parquet" else "42 as n"
        db.execute(f"copy (select {columns}) to '{quote(path)}' (format parquet)")
        if name == "glue":
            csv = root / "csv"
            csv.mkdir()
            (csv / "one.csv").write_text("n\n42\n")
            raw = root / "raw"
            raw.mkdir()
            (raw / "Jack's.csv").write_text('5|"a|é"\n-2|"b""c"\n', encoding="utf-8")
            # Hive's file reader includes data without a .csv suffix and skips hidden files.
            (raw / "more.dat").write_text("9|NA\n8|foo\n")
            (raw / ".hidden.csv").write_text("77|hidden\n")
            (raw / "_SUCCESS").write_text("notanint|marker\n")
            # Cross a full 2048-row vector and consume the tail.
            batches = root / "batches"
            batches.mkdir()
            (batches / "many.csv").write_text("n\n" + "".join(f"{i}\n" for i in range(2051)))
            bad = root / "bad"
            bad.mkdir()
            (bad / "bad.csv").write_text("n\n42\nnotanint\n")
        if name == "delta":
            log = data / "_delta_log"
            log.mkdir()
            schema = {"type": "struct", "fields": [{"name": "n", "type": "integer", "nullable": True, "metadata": {}}]}
            entries = [
                {"protocol": {"minReaderVersion": 1, "minWriterVersion": 2}},
                {"metaData": {"id": "1263af32-4ffd-4923-8a50-16a2af02c832",
                              "format": {"provider": "parquet", "options": {}},
                              "schemaString": json.dumps(schema), "partitionColumns": [], "configuration": {}}},
                {"add": {"path": path.name, "partitionValues": {}, "size": path.stat().st_size,
                         "modificationTime": 0, "dataChange": True}},
            ]
            (log / "00000000000000000000.json").write_text("".join(json.dumps(e) + "\n" for e in entries))
    elif name == "sqlite_scanner":
        with sqlite3.connect(root / "one.sqlite") as connection:
            connection.execute("create table inventory(n integer)")
            connection.execute("insert into inventory values (42)")
        connection.close()
    elif name in ("avro", "iceberg"):
        # Object container file, one record with a zig-zag encoded int value of 42.
        schema = b'{"type":"record","name":"row","fields":[{"name":"n","type":"int"}]}'
        sync = bytes(range(16))
        length = bytes([(2 * len(schema) & 0x7f) | 0x80, len(schema) >> 6])
        (root / "one.avro").write_bytes(b"Obj\x01\x02\x16avro.schema" + length + schema + b"\0" +
                                         sync + b"\x02\x02\x54" + sync)
    elif name == "unity_catalog":
        # Delta portable RoaringBitmapArray with one array container containing row index 7.
        bitmap = struct.pack("<IQI", 1681511377, 1, 0) + struct.pack("<IIHHIH", 12346, 1, 0, 0, 16, 7)
        (root / "one.dv").write_bytes(struct.pack(">I", len(bitmap)) + bitmap + struct.pack(">I", zlib.crc32(bitmap)))


def load_reference(db, path):
    db.execute(f"load '{quote(path)}'")
    loaded, = db.execute("select install_path from duckdb_extensions() where extension_name = ? and loaded",
                         [path.stem]).fetchone()
    if loaded == "(BUILT-IN)":
        return "builtin"
    if filecmp.cmp(path, loaded, shallow=False):
        return "package"
    raise ValueError(f"wrong oracle package {loaded}")


def reference(path, dependencies):
    import duckdb

    # DuckDB links these functions into main. Require their
    # qualified package names on Iceblood to exclude builtins.
    def reference_sql(sql):
        return sql.replace("core_functions.", "") if path.stem == "core_functions" else sql

    root = path.parent
    target = root / "installed"
    result = {"version": duckdb.__version__, "signed": False, "errors": [], "expected": {}}
    with duckdb.connect(config={"extension_directory": str(target), "threads": 1,
                                "autoinstall_known_extensions": False, "autoload_known_extensions": False}) as db:
        # LOAD skips signature checks for already linked extension names. Force a verified
        # installation in a fresh directory even for core_functions, icu, json and parquet.
        for package in [*dependencies, path]:
            db.execute(f"force install '{quote(package)}'")
            installed, = target.rglob(package.name)
            if not filecmp.cmp(package, installed, shallow=False):
                raise ValueError(f"installed bytes differ for {package.name}")
        result["signed"] = True
        try:
            result["dependencies"] = {dep.stem: load_reference(db, dep) for dep in dependencies}
            result["oracle"] = load_reference(db, path)
            fixture(db, path.stem, root)
            for original in probes(path.stem, result["version"]):
                sql = original.replace("@dir", quote(root))
                try:
                    if "@statement" in sql:
                        # Serialize once so both engines receive the same AST.
                        ast, = db.execute("select json_serialize_sql('select 7')").fetchone()
                        sql = sql.replace("@statement", quote(ast))
                    result["expected"][original] = [sql, db.execute(reference_sql(sql)).fetchall()]
                    if path.stem == "excel" and original in MORE_SQL[path.stem]:
                        # The adapter must create its own file before reading it.
                        (root / "out.xlsx").unlink()
                except duckdb.Error as error:
                    result["errors"].append(["reference", sql, str(error)])
            for original, message in rejections(path.stem, result["version"]):
                sql = original.replace("@dir", quote(root))
                try:
                    db.execute(reference_sql(sql)).fetchall()
                except duckdb.Error as error:
                    if message not in str(error).lower():
                        result["errors"].append(["unexpected reference error", sql, str(error)])
                else:
                    result["errors"].append(["reference accepted invalid input", sql])
        except (duckdb.Error, OSError, ValueError) as error:
            result["errors"].append(["reference", str(error)])
    print(json.dumps(result))


def package_name(source):
    return source.name.removesuffix(".gz").removesuffix(".duckdb_extension")


def unpack(source, root):
    name = package_name(source)
    path = root / (name + ".duckdb_extension")
    if source.suffix == ".gz":
        with gzip.open(source, "rb") as compressed, path.open("wb") as out:
            shutil.copyfileobj(compressed, out)
    else:
        shutil.copyfile(source, path)
    return path


def package_abi(path):
    with path.open("rb") as stream:
        stream.seek(-512 + 3 * 32, os.SEEK_END)
        return stream.read(32).rstrip(b"\0").decode() or "CPP"


def dependency_config(path, args):
    abi = package_abi(path)
    if abi == "CPP":
        return str(path)
    if abi == "C_STRUCT_UNSTABLE" and args.v2:
        return f"capi:{args.v2.resolve()}={path}"
    raise ValueError(f"no dependency adapter for {path.name} ({abi})")


def check(args, source, root, result):
    path = unpack(source, root)
    name = path.stem
    result["total"] = len(list(probes(name)))
    result["baseline_total"] = result["total"] - len(MORE_SQL.get(name, ()))
    result["baseline_matched"] = 0
    result["rejections"] = len(REJECTIONS.get(name, ()))
    result["rejected"] = 0
    abi = package_abi(path)
    result["abi"] = abi
    adapter = {"CPP": args.bridge, "C_STRUCT": args.v1, "C_STRUCT_UNSTABLE": args.v2}.get(abi)
    env = dict(os.environ, HOME=str(root), TMPDIR=str(root))
    (root / ".duckdb").mkdir()
    dependencies = []
    for dep in DEPENDENCIES.get(name, ()):
        choices = [p for p in args.extensions if package_name(p) == dep]
        if len(choices) != 1:
            raise ValueError(f"supply exactly one {dep} dependency for {name}")
        dependencies.append(unpack(choices[0], root))
    cmd = [args.reference, "-B", __file__, "--oracle", path, *dependencies]
    p = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=60)
    if p.returncode:
        result["errors"].append(["reference", p.returncode, p.stderr[-1024:]])
        return
    oracle = json.loads(p.stdout)
    expected = oracle.pop("expected")
    result.update(oracle)
    result["total"] = len(list(probes(name, result["version"])))
    result["rejections"] = len(rejections(name, result["version"]))
    if not result["signed"]:
        raise ValueError("reference did not verify the signature")
    if not adapter:
        raise ValueError(f"no adapter for {abi}")
    cli = [args.iceblood, "--no-init", "--workers", "2", "--mode", "json"]
    prefix = [dependency_config(dep, args) for dep in dependencies]

    def load(packages):
        return [*cli, "--extension", f"{adapter.resolve()}={';'.join(packages)}"]

    def run(argv):
        return subprocess.run(argv, env=env, capture_output=True, text=True, timeout=30)

    command = load([*prefix, str(path)])
    p = run([*command, "select 1"])
    result["partial"] = p.stderr.count("DuckDB partial:")
    if p.returncode:
        result["errors"].append(["load", p.returncode, p.stderr[-1024:]])
        return
    result["loaded"] = True
    controls = {"without extension": cli}
    if prefix:
        # Dependency registrations alone must not satisfy the parent's probe.
        p = run([*load(prefix), "select 1"])
        if p.returncode:
            result["errors"].append(["dependency load", p.returncode, p.stderr[-1024:]])
            return
        controls["with dependencies only"] = load(prefix)
    for original, (sql, wanted) in expected.items():
        for label, argv in controls.items():
            control = run([*argv, sql])
            if control.returncode <= 0:
                result["errors"].append([f"unexpected control result {label}", sql, control.returncode])
                break
        else:
            p = run([*command, sql])
            if p.returncode:
                result["errors"].append([sql, p.returncode, p.stderr[-1024:]])
                continue
            # A setup statement can produce its own count before the query.
            from cpp_community import last_result
            rows = last_result(p.stdout)
            if json.dumps(rows) != json.dumps(wanted):
                result["errors"].append([sql, {"expected": wanted, "actual": rows}])
                continue
            result["matched"] += 1
            if original == SQL[name]:
                result["prior_matched"] = 1
            if original in (SQL[name], EXTRA_SQL.get(name)):
                result["baseline_matched"] += 1
    for original, message in rejections(name, result["version"]):
        sql = original.replace("@dir", quote(root))
        p = run([*command, sql])
        if p.returncode <= 0 or message not in p.stderr.lower():
            result["errors"].append(["expected rejection", sql, message, p.returncode, p.stderr[-1024:]])
        else:
            result["rejected"] += 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("--reference", required=True)
    parser.add_argument("--v1", type=Path)
    parser.add_argument("--v2", type=Path)
    parser.add_argument("extensions", type=Path, nargs="+")
    args = parser.parse_args()
    failed = False
    for source in args.extensions:
        result = {"name": package_name(source), "loaded": False, "matched": 0, "prior_matched": 0, "errors": []}
        try:
            with tempfile.TemporaryDirectory() as directory:
                check(args, source, Path(directory).resolve(), result)
        except (OSError, ValueError, KeyError, EOFError, subprocess.SubprocessError) as error:
            result["errors"].append(str(error))
        print(json.dumps(result, ensure_ascii=False), flush=True)
        failed |= bool(result["errors"])
    return int(failed)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--oracle"]:
        reference(Path(sys.argv[2]), [Path(arg) for arg in sys.argv[3:]])
    else:
        sys.exit(main())
