"""Give every unimplemented v2 slot a diagnostic with the correct C calling convention."""

from hashlib import sha256
from pathlib import Path
import re
import sys

# The unstable API changes even between patch releases. Identify the exact pair
# of public headers before generating either the table or the footer check.
releases = {
    ("29da1359d15bb473faf14ceb781a2a2259ac3749311f79516588b13006772278",
     "eee01b7cab77b72343ee10e404ebd7590b523f41cf887168ccd51266b0bfbd31"): ("v2.0.1", 641),
    ("73026a28e5b55952afb6e2e9ce80fd4f76614afedce329da895ccaf85a4a8be6",
     "fa0871d3f5b8e5da9a686c019fcaf8210349440831d5e9228720cbba31ccaa51"): ("v2.0.0", 620),
}


def header(name):
    path = Path(sys.argv[1]) / name
    if not path.is_file():
        sys.exit(f"Set DUCKDB_INCLUDE to DuckDB's src/include (missing {path})")
    return path.read_text(encoding="utf-8")


api = header("duckdb_v2.h")
extension = header("duckdb_extension_v2.h")
key = (sha256(api.encode()).hexdigest(), sha256(extension.encode()).hexdigest())
if key not in releases:
    sys.exit("Expected a matching DuckDB v2.0.1 or v2.0.0 C API header pair")
version, count = releases[key]
print(f'#define VERSION "{version}"')
table = extension.split("} duckdb_ext_api_v2;")[0].split("typedef struct {")[-1]
slots = re.findall(r"DUCKDB_V2_ERROR\s*\(\*(\w+)\)\s*\(([^;]+)\);", table)
if len(slots) != count:
    sys.exit("Cannot read DuckDB's extension API table")
for name, params in slots:
    print(f"static DUCKDB_V2_ERROR unsupported_{name}({params}) {{")
    names = [re.search(r"\w+$", arg)[0] for arg in params.split(",")]
    for arg in names:
        if arg != "err":
            print(f"    (void){arg};")
    slot = "err" if "err" in names else "NULL"
    print(f'    return unsupported({slot}, "unsupported DuckDB API: {name}");')
    print("}")
print("static const duckdb_ext_api_v2 defaults = {")
for name, _ in slots:
    print(f"    .{name} = unsupported_{name},")
print("};")
