#!/usr/bin/env python3
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import sys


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

    def do_GET(self):
        if self.path.rstrip("/").endswith("/models"):
            self._ok(json.dumps({"data": [{"id": "Qwen3.8-27B", "object": "model"}]}))
            return
        self.send_error(404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        self.rfile.read(length)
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
