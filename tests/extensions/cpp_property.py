"""Persist and inspect property graphs using the signed DuckPGQ package."""

import argparse
import json
import os
import select
import subprocess
import tempfile
from pathlib import Path

from host_query import script

ENABLE = "set active_grammar_extensions=['duckpgq']"
TABLES = [
    "create table people(k int primary key, name varchar, other varchar)",
    "insert into people values (1, 'Alice', 'a'), (2, 'Bob', 'b')",
    "create table links(src int, dst int, weight int)",
    "insert into links values (1, 2, 3), (2, 1, 4), (null, null, null)",
]
CREATE = ("create property graph Social vertex tables "
          "(people as p properties (k, name as display_name) label Person) edge tables "
          "(links source key(src) references p(k) destination key(dst) references p(k) "
          "properties are all columns except (src, dst) label Knows)")
COUNT = "select count(*) as id from __duckpgq_internal"
DESCRIBE = ("select label as id, is_vertex_table, source_table, source_pk[1], "
            "destination_fk[1] from describe_property_graph('social') order by label")
ROWS = [("Knows", False, "people", "k", "dst"), ("Person", True, None, None, None)]


def overlapping_creates(binary, plugin, folder, session):
    # Block the first shell at .read after the staged append. The second
    # writer wins, and the first transaction cannot replay its rows.
    cmd = [binary, "--no-init", "--workers", "1", "--folder", folder, "--extension", plugin]
    create = "create property graph race vertex tables (people label First)"
    reader, writer = os.pipe()
    env = os.environ.copy()
    env.pop("ICEBERG_CATALOG_URI", None)
    try:
        with subprocess.Popen(cmd, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, pass_fds=(reader,)) as proc:
            try:
                proc.stdin.write(f"{ENABLE}; begin; {create};\n.print staged\n.read /dev/fd/{reader}\ncommit;\n".encode())
                proc.stdin.close()
                output = b""
                while b"staged\n" not in output:
                    assert select.select([proc.stdout], [], [], 30)[0], output
                    piece = os.read(proc.stdout.fileno(), 4096)
                    assert piece, output
                    output += piece
                session([ENABLE, create.replace("First", "Second")], [])
                os.close(writer)
                writer = None
                assert proc.wait(timeout=30) == 1
                output += proc.stdout.read()
                assert b"another writer" in output, output
            finally:
                if proc.poll() is None:
                    proc.kill()
    finally:
        os.close(reader)
        if writer is not None:
            os.close(writer)
    session(["select label as id from __duckpgq_internal"], [("Second",)])


def checks(binary, bridge, package):
    plugin = f"{bridge}={package}"
    with tempfile.TemporaryDirectory() as folder:
        def session(stmts, expected, **kwargs):
            return script(binary, plugin, stmts, expected, options=("--folder", folder), **kwargs)

        session([ENABLE, *TABLES, CREATE, COUNT,
                 "select create_csr_vertex(0,2,0,1) as id",
                 "select create_csr_edge(0,2,1,1,0,1,99) as id",
                 "select iterativelength(0,2,0,1) as id"], [(2,), (1,), (1,), (1,)])
        # The second connection has no parser setting, session graph or CSR.
        session([DESCRIBE, "select vtables as id from get_pg_vtablenames('social')",
                 "select etables as id from get_pg_etablenames('social')",
                 "select colnames as id from get_pg_vcolnames('social','people') order by 1",
                 "select colnames as id from get_pg_ecolnames('social','links')",
                 "select column_aliases[2] as id from __duckpgq_internal where is_vertex_table"],
                [*ROWS, ("people",), ("links",), ("k",), ("name",), ("weight",), ("display_name",)])
        shown = session([ENABLE, "pragma show_property_graphs", "describe property graph social"], [])
        rows = [r for r in map(json.loads, shown.stdout.splitlines()) if "property_graph" in r]
        assert rows[0] == {"property_graph": "Social"} and len(rows) == 3, rows
        session([ENABLE, CREATE.replace("graph Social", "graph if not exists Social"),
                 "begin", "drop property graph social", COUNT, "rollback", COUNT], [(0,), (2,)])
        session([ENABLE, CREATE, COUNT], [(2,)], error="already exists")
        replacement = "create or replace property graph Social vertex tables (people no properties)"
        session([ENABLE, "begin", replacement, COUNT, "rollback", DESCRIBE], [(1,), *ROWS])
        session([ENABLE, replacement.replace("no properties", "properties (absent)"), DESCRIBE],
                ROWS, error="column absent")
        session([ENABLE, "insert into links values (1, 9, 8)",
                 CREATE.replace("create", "create or replace"), COUNT], [(2,)], error="Incomplete edge")
        session([ENABLE, replacement, "select count(*) as id from get_pg_vcolnames('Social','people')",
                 "begin", "drop property graph Social", "commit", "drop property graph if exists Social"],
                [(0,)])
        session([COUNT], [(0,)])
        session([DESCRIBE], [], error="does not exist")
        qualified = "create property graph net.contacts vertex tables (main.people as member)"
        session([ENABLE, qualified], [], error="Schema with name net does not exist")
        session([ENABLE, "create schema net", qualified], [])
        session(["select label as id from describe_property_graph('contacts')",
                 "select graph_schema as id from __duckpgq_internal"], [("member",), ("net",)])
        session([ENABLE, qualified.replace("net.", "main.")], [], error="already exists")
        session([ENABLE, "drop property graph main.contacts"], [], error="does not exist")
        session([ENABLE, "drop property graph contacts", COUNT], [(0,)])
        session([ENABLE, 'create property graph "É" vertex tables (people)',
                 'create property graph "é" vertex tables (people)', 'drop property graph "É"',
                 'select property_graph as id from __duckpgq_internal', 'drop property graph "é"'], [("é",)])
        overlapping_creates(binary, plugin, folder, session)

    private = [ENABLE, "attach ':memory:' as graphs", "use graphs"]
    script(binary, plugin, [*private, "create table __duckpgq_internal(i int)",
                            "create table a(i int)", "create property graph g vertex tables (a)",
                            "select count(*) as id from __duckpgq_internal"],
           [(0,)], error="invalid __duckpgq_internal")
    script(binary, plugin, [*private, *TABLES, "begin", CREATE, COUNT, "rollback", CREATE, COUNT],
           [(2,), (2,)])
    script(binary, plugin, [*private, "create table records (k int, attrs struct(x int, y int))",
                            "create property graph objects vertex tables (records)",
                            "select colnames as id from get_pg_vcolnames('objects','records') order by 1"],
           [("attrs",), ("k",)])
    print("ok DuckPGQ graph definitions, persistence, inspection and rollback", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("package", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    checks(args.iceblood, args.bridge, args.package)
