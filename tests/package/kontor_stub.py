"""The part of kontor that `aiml package publish`, `venv publish --oci` and `venv update` talk to:
the generic store and the OCI registry, in a directory.  Everything needs the token.

usage: kontor_stub.py <dir> <token> <port-file>
"""
import hashlib
import json
import os
import re
import sys
from http.server import BaseHTTPRequestHandler, HTTPServer

ROOT, TOKEN, PORT_FILE = sys.argv[1:4]


class Kontor(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def answer(self, status, body=b"", kind="application/octet-stream"):
        self.send_response(status)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def allowed(self):
        if self.headers.get("Authorization") == "Bearer " + TOKEN:
            return True
        self.answer(401, b'{"error":"authentication required"}')
        return False

    def file(self):
        m = re.fullmatch(r"/v2/([^/]+)/(manifests|blobs)/([^/?]+)", self.path)
        if m:
            return os.path.join(ROOT, "oci", m[1], m[2], m[3])
        return os.path.join(ROOT, self.path.lstrip("/"))

    def do_GET(self):
        if not self.allowed():
            return
        m = re.fullmatch(r"/v2/([^/]+)/tags/list", self.path)
        if m:
            where = os.path.join(ROOT, "oci", m[1], "manifests")
            tags = sorted(os.listdir(where)) if os.path.isdir(where) else []
            self.answer(200, json.dumps({"name": m[1], "tags": tags}).encode(), "application/json")
            return
        if not os.path.isfile(self.file()):
            self.answer(404, b"not found")
            return
        with open(self.file(), "rb") as f:
            self.answer(200, f.read())

    do_HEAD = do_GET

    def store(self, where):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        os.makedirs(os.path.dirname(where), exist_ok=True)
        with open(where, "wb") as f:
            f.write(body)
        return hashlib.sha256(body).hexdigest()

    def do_PUT(self):
        if not self.allowed():
            return
        got = self.store(self.file())
        if self.path.startswith("/generic/") and self.headers.get("X-Checksum-Sha256") != got:
            os.remove(self.file())
            self.answer(400, b'{"error":"checksum"}')
            return
        self.answer(201, b"{}")

    def do_POST(self):
        if not self.allowed():
            return
        m = re.fullmatch(r"/v2/([^/]+)/blobs/uploads/\?digest=(.+)", self.path)
        if not m:
            self.answer(404)
            return
        got = "sha256:" + self.store(os.path.join(ROOT, "oci", m[1], "blobs", m[2]))
        self.answer(201 if got == m[2] else 400)


server = HTTPServer(("127.0.0.1", 0), Kontor)
with open(PORT_FILE + ".tmp", "w") as out:
    out.write(str(server.server_port))
os.rename(PORT_FILE + ".tmp", PORT_FILE)
server.serve_forever()
