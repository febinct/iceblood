"""Export and recover a remote Delta table with a signed package and a loopback S3 store."""

import argparse
from contextlib import contextmanager
from hashlib import sha256
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import tempfile
import threading
from unittest.mock import patch
from urllib.parse import parse_qs, unquote, urlsplit
from xml.sax.saxutils import escape

from cpp_commit import command, quote, run, setup


def etag(data):
    return f'"{sha256(data).hexdigest()}"'


class Store(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def send(self, code, data=b"", **headers):
        self.send_response(code)
        self.send_header("Content-Length", str(len(data)))
        for key, value in headers.items():
            self.send_header(key, value)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def listing(self, bucket, query):
        if self.server.truncated:
            return self.send(200, b"<ListBucketResult><IsTruncated>true</IsTruncated></ListBucketResult>")
        prefix = query["prefix"][0]
        keys = sorted(key[len(bucket):] for key in self.server.files if key.startswith(bucket + prefix)
                      and "/" not in key[len(bucket) + len(prefix):])
        # Force a second page even with only the first version.
        start = int(query.get("continuation-token", [0])[0])
        end = min(len(keys), start + 2)
        items = [f"<IsTruncated>{str(end < len(keys)).lower()}</IsTruncated>"]
        for key in keys[start:end]:
            data = self.server.files[bucket + key]
            items.append(f"<Contents><Key>{escape(key)}</Key><Size>{len(data)}</Size>"
                         f"<ETag>{etag(data)}</ETag></Contents>")
        if end < len(keys):
            items.append(f"<NextContinuationToken>{end}</NextContinuationToken>")
        self.send(200, ("<ListBucketResult>" + "".join(items) + "</ListBucketResult>").encode())

    def do_GET(self):
        url = urlsplit(self.path)
        key = unquote(url.path).lstrip("/")
        query = parse_qs(url.query)
        if "list-type" in query:
            return self.listing(key, query)
        data = self.server.files.get(key)
        if data is None:
            return self.send(404)
        if self.server.oversized == key:
            self.send_response(200)
            self.send_header("Content-Length", "900000000")
            self.end_headers()
            self.close_connection = True
            return
        if "Range" not in self.headers:
            return self.send(200, data, ETag=etag(data))
        low, high = self.headers["Range"].removeprefix("bytes=").split("-")
        size = len(data)
        start = int(low) if low else max(0, size - int(high))
        end = min(size - 1, int(high)) if low and high else size - 1
        if start > end:
            return self.send(416)
        self.send(206, data[start:end + 1], ETag=etag(data), **{"Content-Range": f"bytes {start}-{end}/{size}"})

    do_HEAD = do_GET

    def do_PUT(self):
        data = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        key = unquote(urlsplit(self.path).path).lstrip("/")
        store = self.server
        operation = self.command, key
        if not self.headers.get("Authorization", "").startswith("AWS4-HMAC-SHA256 "):
            return self.send(401)
        if store.disappear and operation == ("PUT", store.disappear[0]):
            for name in store.disappear[1:]:
                del store.files[name]
            store.disappear = None
        if store.timeout == operation:
            return self.send(408)
        if store.reject == operation:
            return self.send(403)
        # A concurrent client changes the object after the exporter's last read.
        if store.race and operation == store.race[0]:
            store.files[key] = store.race[1]
            store.race = None
        if self.headers.get("If-None-Match") == "*" and self.command == "PUT":
            if key in store.files:
                return self.send(412)
        elif "If-Match" in self.headers:
            if key not in store.files or self.headers["If-Match"] != etag(store.files[key]):
                return self.send(412)
        else:
            return self.send(428)
        store.writes.append(operation)
        if self.command == "DELETE":
            del store.files[key]
            return self.send(204)
        store.files[key] = data
        self.send(200, ETag=etag(data))

    do_DELETE = do_PUT


@contextmanager
def s3():
    with ThreadingHTTPServer(("127.0.0.1", 0), Store) as store:
        store.truncated = False
        store.oversized = None
        store.files = {}
        store.writes = []
        store.reject = store.race = store.timeout = store.disappear = None
        thread = threading.Thread(target=store.serve_forever, daemon=True)
        thread.start()
        endpoint = f"http://127.0.0.1:{store.server_port}"
        try:
            with patch.dict(os.environ, AWS_ENDPOINT_URL=endpoint, AWS_ENDPOINT_URL_S3=endpoint,
                            AWS_ACCESS_KEY_ID="test", AWS_SECRET_ACCESS_KEY="test", AWS_REGION="us-east-1",
                            AWS_EC2_METADATA_DISABLED="true", NO_PROXY="127.0.0.1", no_proxy="127.0.0.1",
                            HTTPS_PROXY="", HTTP_PROXY=""):
                yield store
        finally:
            store.shutdown()
            thread.join()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iceblood")
    parser.add_argument("bridge", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    cmd = command(args.iceblood, args.bridge, args.package)
    root = "inventory/stock"
    log = root + "/_delta_log"
    lock = log + "/.iceblood.lock"
    hint = log + "/_last_checkpoint"
    first = f"{log}/{0:020}.json"
    second = f"{log}/{1:020}.json"
    cp = f"{log}/{0:020}.checkpoint.parquet"
    cp2 = f"{log}/{1:020}.checkpoint.parquet"
    export = "select table_name, status from delta_export()"
    with s3() as store, tempfile.TemporaryDirectory() as folder:
        local = Path(folder, "stock")
        sql = setup(local, args.iceblood).replace(quote(local), f"'s3://{root}'")
        data = store.files
        part = (local / "part.parquet").read_bytes()
        data[root + "/part.parquet"] = part
        # Preflight must detect a foreign log without writing even a lock.
        data[first] = b'{"commitInfo":{}}\n'
        store.oversized = first
        run([*cmd, "--memory", "128"], sql + export, "object exceeds read limit")
        store.oversized = None
        run(cmd, sql + export, "existing Delta log")
        assert not store.writes
        del data[first]
        token = b"iceblood-delta-1 4911d313-42eb-41cb-bd71-85d8f57828cb "
        data[lock] = token + b"9999999999999"
        run(cmd, sql + export, "concurrent Delta")
        assert not store.writes
        data[lock] = token + b"1"
        # The expired lease can be reclaimed. A competing commit still wins.
        store.race = (("PUT", first), b"other writer")
        run(cmd, sql + export, "concurrent Delta")
        assert data.pop(first) == b"other writer" and lock not in data and cp not in data
        # Timeout is ambiguous, so keep the lease until expiration.
        store.timeout = ("PUT", first)
        run(cmd, sql + export, "408")
        assert first not in data and lock in data
        store.timeout = None
        run(cmd, sql + export, "concurrent Delta")
        data[lock] = token + b"1"
        store.reject = ("PUT", cp)
        run(cmd, sql + export, "403")
        assert first in data and cp not in data and hint not in data and lock not in data
        published = data[first]
        assert json.loads(published.splitlines()[3])["add"]["path"] == "part.parquet"
        store.reject = ("PUT", hint)
        run(cmd, sql + export, "403")
        assert cp in data and data[cp][:4] == data[cp][-4:] == b"PAR1" and hint not in data
        assert data[first] == published and lock not in data
        store.reject = None
        assert run(cmd, sql + export) == [["inventory.stock", "needs_export"]]
        assert json.loads(data[hint]) == {"version": 0, "size": 3}
        before = data.copy()
        store.writes.clear()
        run(cmd, sql + export)
        assert data == before and all(key == lock for _, key in store.writes)
        store.disappear = (lock, first, cp, hint)
        run(cmd, sql + export, "log changed after preflight")
        assert not {lock, first, cp, hint}.intersection(data)
        data.update(before)
        store.reject = ("DELETE", lock)
        run(cmd, sql + export, "403")
        assert lock in data
        data[lock] = token + b"1"
        store.reject = None
        data[cp] = b"foreign"
        run(cmd, sql + export, "checkpoint")
        assert data[cp] == b"foreign"
        data[cp] = before[cp]
        # A competing update after replay must not regress the pointer.
        changed = (sql + "insert into ducklake_snapshot values (2); "
                   "insert into ducklake_snapshot_changes values (2,'deleted_from_table:2'); "
                   "create table ducklake_inlined_delete_2(file_id bigint, row_id bigint); "
                   "insert into ducklake_inlined_delete_2 values (1,0); ")
        later = b'{"version":7,"size":4}\n'
        store.race = (("PUT", hint), later)
        run(cmd, changed + export, "concurrent Delta")
        assert data[hint] == later and lock not in data and second in data and cp2 in data
        vector, = [key for key in data if key.startswith(root + "/deletion_vector_")]
        assert store.writes.index(("PUT", vector)) < store.writes.index(("PUT", second))
        data[hint] = before[hint]
        run(cmd, changed + export)
        assert json.loads(data[hint]) == {"version": 1, "size": 4}
        assert data[first] == published
        run(cmd, sql + export, "stale DuckLake snapshot")
        side = data[vector]
        data[vector] = b"foreign"
        run(cmd, changed + export, "conflicting Delta deletion vector")
        assert data[vector] == b"foreign" and lock not in data
        data[vector] = side
        dropped = sql + "insert into ducklake_snapshot values (12); update ducklake_table set end_snapshot=12; " + export
        store.truncated = True
        before = data.copy()
        run(cmd, dropped, "incomplete object listing")
        assert data == before
        store.truncated = False
        data[log + "/README"] = b"keep"
        store.reject = ("DELETE", second)
        run(cmd, dropped, "403")
        assert first in data and second in data and not {cp, cp2, hint, lock}.intersection(data)
        store.reject = None
        assert run(cmd, dropped) == [["inventory.stock", "removed_dropped"]]
        assert not {first, second, lock, vector}.intersection(data)
        assert data[log + "/README"] == b"keep" and data[root + "/part.parquet"] == part
    print("Remote Delta publication, conditional updates, recovery and cleanup passed")


if __name__ == "__main__":
    main()
