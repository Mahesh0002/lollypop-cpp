#!/usr/bin/env python3
"""Logging observation proxy for the spike (never logs the target URL).

Usage: logging_proxy.py <port> <url-file> <log-file>
Forwards GET/HEAD with the client's Range header to the presigned target,
streams the response back, and appends one JSON line per request to the log:
path, range header, upstream status, content-range, bytes forwarded.
"""
import json, sys, urllib.request, urllib.error
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

TARGET = ""
LOG = None

class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass
    def _handle(self, head_only):
        range_header = self.headers.get("Range", "")
        headers = {}
        if range_header:
            headers["Range"] = range_header
        req = urllib.request.Request(TARGET, headers=headers,
                                     method="HEAD" if head_only else "GET")
        record = {"path": self.path.split("?")[0], "range": range_header,
                  "method": "HEAD" if head_only else "GET"}
        try:
            resp = urllib.request.urlopen(req, timeout=120)
            record["status"] = resp.status
            record["content_range"] = resp.headers.get("Content-Range")
            record["content_length"] = resp.headers.get("Content-Length")
            self.send_response(resp.status)
            for key in ("Content-Type", "Content-Length", "Content-Range", "Accept-Ranges"):
                val = resp.headers.get(key)
                if val:
                    self.send_header(key, val)
            self.end_headers()
            sent = 0
            if not head_only:
                try:
                    while True:
                        chunk = resp.read(65536)
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                        sent += len(chunk)
                except (BrokenPipeError, ConnectionResetError):
                    record["client_closed_early"] = True
            record["bytes_forwarded"] = sent
        except urllib.error.HTTPError as e:
            record["status"] = e.code
            record["bytes_forwarded"] = 0
            self.send_response(e.code)
            self.send_header("Content-Length", "0")
            self.end_headers()
        except Exception as e:  # keep the log useful without secrets
            record["status"] = 0
            record["error"] = type(e).__name__
            try:
                self.send_response(502); self.send_header("Content-Length", "0"); self.end_headers()
            except Exception:
                pass
        with open(LOG, "a", encoding="utf-8") as fh:
            fh.write(json.dumps(record) + "\n")
    def do_GET(self): self._handle(False)
    def do_HEAD(self): self._handle(True)

def main():
    global TARGET, LOG
    port = int(sys.argv[1])
    TARGET = Path(sys.argv[2]).read_text().strip()
    LOG = sys.argv[3]
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()

if __name__ == "__main__":
    main()
