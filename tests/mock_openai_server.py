#!/usr/bin/env python3
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
import sys

REQUIRED_KEY = os.environ.get("MOCK_REQUIRE_KEY", "")


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        return

    def _ok(self, body):
        raw = body.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def _authorized(self):
        if not REQUIRED_KEY:
            return True
        if self.headers.get("Authorization", "") == "Bearer " + REQUIRED_KEY:
            return True
        raw = b'{"error":"Unauthorized"}'
        self.send_response(401)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)
        return False

    def do_GET(self):
        if not self._authorized():
            return
        if self.path.rstrip("/").endswith("/models"):
            self._ok(json.dumps({"data": [{"id": "Qwen3.8-27B", "object": "model"}]}))
            return
        self.send_error(404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        self.rfile.read(length)
        if not self._authorized():
            return
        if "chat/completions" in self.path:
            self._ok(json.dumps({
                "choices": [{"message": {"role": "assistant", "content": "E2E_OK"}}]
            }))
            return
        self.send_error(404)


def main():
    httpd = HTTPServer(("127.0.0.1", 0), Handler)
    port = httpd.server_address[1]
    print(port, flush=True)
    httpd.serve_forever()


if __name__ == "__main__":
    sys.exit(main())
