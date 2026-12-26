"""Run the C++ transport fixture against an isolated loopback server."""

from contextlib import contextmanager
import errno
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from itertools import count
from pathlib import Path
import ssl
import subprocess
import sys
from tempfile import TemporaryDirectory
import threading
import time


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, status, body=b"", headers=()):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, value)
        if status != 204:
            self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD" and body:
            self.wfile.write(body)

    def do_GET(self):
        if self.path == "/get" and self.headers.get("X-Sent") == "test":
            self.reply(200, b"hello", [("X-Sample", "first"), ("X-Sample", "second")])
        elif self.path == "/redirect":
            self.reply(302, headers=[("Location", "/get")])
        elif self.path == "/redirect-other":
            self.reply(302, headers=[("Location", self.server.other + "/forbidden")])
        elif self.path == "/forbidden":
            self.server.redirected = True
            self.reply(200)
        elif self.path == "/empty":
            self.reply(200)
        elif self.path == "/error":
            self.reply(404, b"missing")
        elif self.path == "/slow":
            time.sleep(0.3)
            try:
                self.reply(200, b"hello")
            except (BrokenPipeError, ConnectionResetError):
                pass  # The client deliberately times out.
        elif self.path == "/limited":
            self.reply(503)
        elif self.path == "/throttle":
            if next(self.server.throttles) % 2:
                self.reply(429, headers=[("Retry-After", "1")])
            else:
                self.reply(200, b"hello")
        elif self.path == "/retry":
            if next(self.server.attempts) % 2:
                self.reply(500)
            else:
                self.reply(200, b"hello")
        else:
            self.reply(400)

    def do_HEAD(self):
        self.reply(200 if self.path == "/head" else 400, headers=[("X-Sample", "first")])

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        if self.path == "/echo":
            self.reply(200, body)
        elif self.path == "/slow":
            self.do_GET()
        else:
            self.reply(400)

    do_PUT = do_POST

    def do_DELETE(self):
        self.reply(204 if self.path == "/delete" else 400)

    def do_OPTIONS(self):
        self.reply(200 if self.path == "/options" else 400)


def loopback():
    for port in range(4900, 5000):
        try:
            return ThreadingHTTPServer(("127.0.0.1", port), Handler)
        except OSError as e:
            if e.errno != errno.EADDRINUSE:
                raise
    raise RuntimeError("no loopback port available")


@contextmanager
def serve(tls=None):
    with loopback() as server:
        server.attempts = count(1)
        server.throttles = count(1)
        server.redirected = False
        if tls:
            server.socket = tls.wrap_socket(server.socket, server_side=True)
        server.url = f"{'https' if tls else 'http'}://127.0.0.1:{server.server_port}"
        thread = threading.Thread(target=server.serve_forever, args=(0.05,))
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


def self_signed():
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    with TemporaryDirectory() as directory:
        cert = Path(directory) / "cert.pem"
        key = Path(directory) / "key.pem"
        subprocess.run([
            "openssl", "req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
            "-nodes", "-x509", "-days", "1", "-subj", "/CN=127.0.0.1",
            "-addext", "subjectAltName=IP:127.0.0.1", "-keyout", key, "-out", cert,
        ], check=True)
        context.load_cert_chain(cert, key)
    return context


if __name__ == "__main__":
    with serve() as server, serve() as other, serve(self_signed()) as tls:
        server.other = other.url
        subprocess.run([Path(sys.argv[1]).resolve(), server.url, tls.url], check=True, timeout=30)
        assert not other.redirected, "followed a cross-origin redirect"
