"""Generate type-correct fallbacks for DuckDB's append-only C v1 table."""

from hashlib import sha256
from pathlib import Path
import re
import sys


def header(filename, digest):
    path = Path(sys.argv[1]) / filename
    if not path.is_file():
        sys.exit(f"Set DUCKDB_INCLUDE to DuckDB's src/include (missing {path})")
    source = path.read_text(encoding="utf-8")
    if sha256(source.encode()).hexdigest() != digest:
        sys.exit(f"Expected DuckDB v2.0.1's {filename}")
    return source


header("duckdb.h", "1c79e6def4d34d0053d0976b292dd7ca558355dd62cd9d6242ff0cf3dfdd1f99")
extension = header("duckdb_extension.h", "a67312ee4c88b1c3ede25af0a74c253ce39354efe1c3beaf576c441451f84a36")
table = extension.split("} duckdb_ext_api_v1;")[0].split("typedef struct {")[-1]
slots = re.findall(r"^\s*([\w *]+?)\s*\(\*(\w+)\)\s*\(([^;]+)\);", table, re.M)
if len(slots) != 548:
    sys.exit("Could not read all DuckDB C v1 slots")

failure = {
    "duckdb_state": "DuckDBError",
    "duckdb_pending_state": "DUCKDB_PENDING_ERROR",
    "duckdb_error_type": "DUCKDB_ERROR_NOT_IMPLEMENTED",
    "const char *": '"unsupported DuckDB API"',
}
for result, name, params in slots:
    print(f"static {result} unsupported_{name}({params}) {{")
    for param in params.split(",") if params != "void" else []:
        arg = re.search(r"\w+$", param)[0]
        if arg.startswith("out_") and "*" in param and "struct Arrow" not in param:
            print(f"    if ({arg}) memset({arg}, 0, sizeof(*{arg}));")
        else:
            print(f"    (void){arg};")
    print(f'    ib_duck_error("unsupported DuckDB API: {name}");')
    if result != "void":
        print(f"    return {failure.get(result, f'({result}){{0}}')};")
    print("}")
print("static const duckdb_ext_api_v1 defaults = {")
for _, name, _ in slots:
    print(f"    .{name} = unsupported_{name},")
print("};")
