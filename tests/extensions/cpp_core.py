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


def probes(name):
    if sql := SQL[name]:
        yield sql
    if sql := EXTRA_SQL.get(name):
        yield sql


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
            for original in probes(path.stem):
                sql = original.replace("@dir", quote(root))
                try:
                    if "@statement" in sql:
                        # Serialize once so both engines receive the same AST.
                        ast, = db.execute("select json_serialize_sql('select 7')").fetchone()
                        sql = sql.replace("@statement", quote(ast))
                    result["expected"][original] = [sql, db.execute(sql).fetchall()]
                except duckdb.Error as error:
                    result["errors"].append(["reference", sql, str(error)])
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
            rows = [list(row.values()) for row in json.loads(p.stdout)]
            if json.dumps(rows) != json.dumps(wanted):
                result["errors"].append([sql, {"expected": wanted, "actual": rows}])
                continue
            result["matched"] += 1
            if original == SQL[name]:
                result["prior_matched"] = 1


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
