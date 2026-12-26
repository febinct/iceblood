"""Compare trusted DuckDB core packages with Iceblood in a network-isolated test environment.

Pass the matching DuckDB Python executable to --reference. Only that subprocess imports
DuckDB. Supply uncompressed packages or NAME[.duckdb_extension].gz, keeping avro beside
iceberg for the reference dependency. Some packages (notably motherduck) attempt network
access during initialization, even with autoload disabled.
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


# One local probe per package. For extensions providing only a parser or a filesystem,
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
    "parquet": "select n from read_single_parquet_file('@dir/data/one.parquet')",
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


def quote(path):
    return str(path).replace("'", "''")


def fixture(db, name, root):
    if name in ("lance", "vortex"):
        db.execute(f"copy (select 42 as n) to '{quote(root)}/one.{name}' (format {name})")
    elif name in ("parquet", "delta", "glue"):
        data = root / "data"
        data.mkdir()
        path = data / "one.parquet"
        db.execute(f"copy (select 42 as n) to '{quote(path)}' (format parquet)")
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
    elif name == "avro":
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


def reference(path, dependency):
    import duckdb

    root = path.parent
    target = root / "installed"
    result = {"version": duckdb.__version__, "signed": False}
    with duckdb.connect(config={"extension_directory": str(target), "threads": 1,
                                "autoinstall_known_extensions": False, "autoload_known_extensions": False}) as db:
        # LOAD skips signature checks for already linked extension names. Force a verified
        # installation in a fresh directory even for core_functions, icu, json and parquet.
        db.execute(f"force install '{quote(path)}'")
        installed, = target.rglob(path.name)
        if not filecmp.cmp(path, installed, shallow=False):
            raise ValueError(f"installed bytes differ for {path.name}")
        result["signed"] = True
        try:
            if dependency:
                db.execute(f"force install '{quote(dependency)}'")
                db.execute("load avro")
            db.execute(f"load '{quote(path)}'")
            loaded, = db.execute("select install_path from duckdb_extensions() where extension_name = ? and loaded",
                                 [path.stem]).fetchone()
            if loaded == "(BUILT-IN)":
                result["oracle"] = "builtin"
            elif filecmp.cmp(path, loaded, shallow=False):
                result["oracle"] = "package"
            else:
                raise ValueError(f"wrong oracle package {loaded}")
            if sql := SQL[path.stem]:
                fixture(db, path.stem, root)
                if "@statement" in sql:
                    # Serialize once so both engines receive the same AST.
                    ast, = db.execute("select json_serialize_sql('select 7')").fetchone()
                    sql = sql.replace("@statement", quote(ast))
                    result["sql"] = sql
                result["expected"] = db.execute(sql.replace("@dir", quote(root))).fetchall()
        except (duckdb.Error, OSError, ValueError) as error:
            result["errors"] = [["reference", str(error)]]
    print(json.dumps(result))


def unpack(source, root):
    name = source.name.removesuffix(".gz").removesuffix(".duckdb_extension")
    path = root / (name + ".duckdb_extension")
    if source.suffix == ".gz":
        with gzip.open(source, "rb") as compressed, path.open("wb") as out:
            shutil.copyfileobj(compressed, out)
    else:
        shutil.copyfile(source, path)
    return path


def check(args, source, root, result):
    path = unpack(source, root)
    name = path.stem
    sql = SQL[name]
    result["total"] = int(bool(sql))
    with path.open("rb") as stream:
        stream.seek(-512 + 3 * 32, os.SEEK_END)
        abi = stream.read(32).rstrip(b"\0").decode() or "CPP"
    result["abi"] = abi
    adapter = {"CPP": args.bridge, "C_STRUCT": args.v1, "C_STRUCT_UNSTABLE": args.v2}.get(abi)
    env = dict(os.environ, HOME=str(root), TMPDIR=str(root))
    (root / ".duckdb").mkdir()
    cmd = [args.reference, "-B", __file__, "--oracle", str(path)]
    if name == "iceberg":
        cmd.append(str(unpack(source.with_name("avro" + source.name[len(name):]), root)))
    p = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=60)
    if p.returncode:
        result["errors"].append(["reference", p.returncode, p.stderr[-1024:]])
        return
    oracle = json.loads(p.stdout)
    expected = oracle.pop("expected", None)
    sql = oracle.pop("sql", sql)
    result.update(oracle)
    if not result["signed"]:
        raise ValueError("reference did not verify the signature")
    if not adapter:
        raise ValueError(f"no adapter for {abi}")
    cli = [args.iceblood, "--no-init", "--workers", "2", "--mode", "json"]
    command = [*cli, "--extension", f"{adapter.resolve()}={path}"]

    def run(argv):
        return subprocess.run(argv, env=env, capture_output=True, text=True, timeout=30)

    p = run([*command, "select 1"])
    result["partial"] = p.stderr.count("DuckDB partial:")
    if p.returncode:
        result["errors"].append(["load", p.returncode, p.stderr[-1024:]])
        return
    result["loaded"] = True
    if not sql or expected is None:
        return
    sql = sql.replace("@dir", quote(root))
    control = run([*cli, sql])
    if control.returncode <= 0:
        result["errors"].append(["unexpected control result without extension", sql, control.returncode])
        return
    p = run([*command, sql])
    if p.returncode:
        result["errors"].append([sql, p.returncode, p.stderr[-1024:]])
        return
    rows = [list(row.values()) for row in json.loads(p.stdout)]
    if json.dumps(rows) != json.dumps(expected):
        result["errors"].append([sql, {"expected": expected, "actual": rows}])
        return
    result["matched"] = 1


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
        result = {"name": source.name.split(".")[0], "loaded": False, "matched": 0, "errors": []}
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
        reference(Path(sys.argv[2]), sys.argv[3] if len(sys.argv) > 3 else None)
    else:
        sys.exit(main())
