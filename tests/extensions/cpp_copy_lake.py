"""Signed Hudi and DuckPort packages, local tables and a loopback Iceberg REST catalog."""

import fcntl
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import sys
import tempfile
import threading
import time
import uuid

from check import cli


def snapshot(root):
    return {p: p.read_bytes() for p in root.rglob("*") if p.is_file()}


def hudi(run):
    for version in (6, 8):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            table = root / "test"
            write = f"copy (select 1 as id) to '{table}' (format hudi)"
            run(write, error="requires an existing Hudi table directory")
            assert not list(root.iterdir())
            meta = table / ".hoodie"
            meta.mkdir(parents=True)
            (meta / "hoodie.properties").write_text(
                "hoodie.table.name=test\nhoodie.table.type=COPY_ON_WRITE\n"
                f"hoodie.table.version={version}\nhoodie.table.recordkey.fields=id\n"
                "hoodie.table.base.file.format=PARQUET\nhoodie.table.partition.fields=\n"
                f"hoodie.timeline.layout.version={1 if version == 6 else 2}\n"
                "hoodie.table.record.merge.strategy=append_only\nhoodie.populate.meta.fields=false\n"
            )
            run(write, [(1,)])
            original = snapshot(table)
            assert len(list(meta.rglob("*.commit"))) == 1
            run(write.replace("1 as id", "i::integer as id from range(2, 4100) t(i)"), [(4098,)])
            assert len(list(meta.rglob("*.commit"))) == 2
            assert all(p.read_bytes() == b for p, b in original.items())
            run(f"select count(*), sum(id) from read_parquet('{table}/*.parquet')", [(4099, 4099 * 2050)])
            run(f"select count(*), sum(id) from hudi_scan('{table}')", [(4099, 4099 * 2050)])
            before = snapshot(root)
            run(write.replace("1 as id", "1 as id where false"), [(0,)])
            run(write.replace("1 as id", "1 as other"), error="schema")
            run("begin; " + write, error="requires autocommit")
            run(write.replace("format hudi", "format hudi, extra true"), error="only FORMAT HUDI")
            fd = os.open(table, os.O_RDONLY | os.O_DIRECTORY)
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                run(write, error="cannot lock Hudi table")
            finally:
                os.close(fd)
            assert before == snapshot(root) and list(root.iterdir()) == [table]


class Catalog(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, code, doc):
        body = json.dumps(doc).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/v1/config":
            return self.reply(200, {"defaults": {}, "overrides": {}})
        if path == "/v1/namespaces/ns/tables/rows" and self.server.visible:
            return self.reply(200, self.server.visible)
        kind = "NoSuchViewException" if "/views/" in path else "NoSuchTableException"
        self.reply(404, {"error": {"type": kind, "message": "missing", "code": 404}})

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        server = self.server
        server.writes.append(request)
        if self.path == "/v1/namespaces/ns/tables":
            assert request["stage-create"] is True and request["name"] == "rows"
            assert not server.visible
            location = server.root / "ns" / "rows"
            server.draft = {
                "format-version": 2, "table-uuid": str(uuid.uuid4()), "location": str(location),
                "last-sequence-number": 0, "last-updated-ms": int(time.time() * 1000),
                "last-column-id": 1, "schemas": [request["schema"]], "current-schema-id": 0,
                "partition-specs": [request["partition-spec"]], "default-spec-id": 0,
                "last-partition-id": 999, "sort-orders": [request["write-order"]],
                "default-sort-order-id": 0, "properties": {},
            }
            return self.reply(200, {"metadata": server.draft, "config": {}})
        assert self.path == "/v1/namespaces/ns/tables/rows"
        assert {"type": "assert-create"} in request["requirements"]
        assert not server.visible
        changes = {u["action"]: u for u in request["updates"]}
        snap = changes["add-snapshot"]["snapshot"]
        assert changes["set-snapshot-ref"]["snapshot-id"] == snap["snapshot-id"]
        assert Path(snap["manifest-list"]).is_file()
        assert changes["assign-uuid"]["uuid"] == server.draft["table-uuid"]
        doc = dict(server.draft, snapshots=[snap], refs={"main": {
            "snapshot-id": snap["snapshot-id"], "type": "branch",
        }})
        doc["last-sequence-number"] = snap["sequence-number"]
        doc["current-snapshot-id"] = snap["snapshot-id"]
        path = Path(doc["location"]) / "metadata" / "00001.metadata.json"
        path.write_text(json.dumps(doc))
        server.visible = {"metadata": doc, "metadata-location": str(path)}
        self.reply(200, server.visible)


def iceberg(run):
    with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Catalog) as server:
        server.root = Path(tmp).resolve()
        server.writes = []
        server.visible = None
        uri = f"http://127.0.0.1:{server.server_port}"
        attach = f"attach '' as localcat (type iceberg, uri '{uri}', authorization_type 'none'); "
        write = ("copy (select i as id from range(4099) t(i)) to 'ns.rows' "
                 f"(format duckport_iceberg, catalog_uri '{uri}', storage_root '{server.root}')")
        thread = threading.Thread(target=server.serve_forever, args=(0.05,))
        thread.start()
        try:
            run("copy (select 1 as id) to 'ns.rows' (format duckport_iceberg)", error="requires CATALOG_URI")
            run(write, error="one attached REST catalog")
            run(attach.replace("none'", "none', read_only true") + write, error="READ_ONLY")
            run(attach.replace("none'", "none', stage_create_tables false") + write, error="STAGE_CREATE")
            assert not server.writes
            run(attach + write.replace(str(server.root), str(server.root / "other")), error="outside STORAGE_ROOT")
            assert len(server.writes) == 1 and not server.visible and not snapshot(server.root)
            run(attach + write, [(4099,)])
            assert len(server.writes) == 3 and server.visible
            run(attach + "select count(*), sum(id) from localcat.ns.rows", [(4099, 4099 * 2049)])
            before = snapshot(server.root)
            run(attach + write, error="exists")
            assert before == snapshot(server.root) and len(server.writes) == 3
        finally:
            server.shutdown()
            thread.join()


def checks(binary, adapter, *packages):
    for package in packages:
        run = cli(binary, f"{Path(adapter).resolve()}={Path(package).resolve()}", workers=1)
        {"hudi": hudi, "duckport": iceberg}[Path(package).stem](run)


if __name__ == "__main__":
    checks(*sys.argv[1:])
