#!/usr/bin/env python3
"""Fault-injection HTTP server for the spike. Path prefix selects behaviour:
ok/403/404/416/500/redirect/redirect-dead/slow/reset. Serves FLAC_FILE."""
import os, sys, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

FLAC = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("FAULT_FLAC", "")

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self): self.handle_mode(False)
    def do_HEAD(self): self.handle_mode(True)
    def handle_mode(self, head):
        parts = [p for p in self.path.split("/") if p]
        mode = parts[0] if parts else "ok"
        try:
            size = os.path.getsize(FLAC)
        except OSError:
            self.send_response(500); self.send_header("Content-Length", "0"); self.end_headers(); return
        if mode == "redirect":
            self.send_response(302)
            self.send_header("Location", "/ok/file.flac")
            self.send_header("Content-Length", "0"); self.end_headers(); return
        if mode == "redirect-dead":
            self.send_response(302)
            self.send_header("Location", "http://127.0.0.1:9/dead.flac")
            self.send_header("Content-Length", "0"); self.end_headers(); return
        if mode in ("403", "404", "416", "500"):
            self.send_response(int(mode))
            if mode == "416":
                self.send_header("Content-Range", f"bytes */{size}")
            self.send_header("Content-Length", "0"); self.end_headers(); return
        if mode == "reset":
            self.send_response(200)
            self.send_header("Content-Length", str(size))
            self.send_header("Content-Type", "audio/flac")
            self.end_headers()
            with open(FLAC, "rb") as fh:
                self.wfile.write(fh.read(4096))
            self.connection.setsockopt(0, 0, 0) if False else None
            # Abrupt close with unread data pending triggers RST on loopback.
            self.connection.close()
            return
        # ok / slow: range-aware serving of the fixture
        start, end, status = 0, size - 1, 200
        range_h = self.headers.get("Range", "")
        if range_h.startswith("bytes=") and "-" in range_h:
            first, _, last = range_h[6:].partition("-")
            try:
                start = int(first) if first else 0
                end = int(last) if last else size - 1
            except ValueError:
                pass
            if start > 0 or last:
                status = 206
                end = min(end, size - 1)
        length = end - start + 1
        self.send_response(status)
        self.send_header("Content-Type", "audio/flac")
        self.send_header("Content-Length", str(length))
        self.send_header("Accept-Ranges", "bytes")
        if status == 206:
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        self.end_headers()
        if head: return
        with open(FLAC, "rb") as fh:
            fh.seek(start)
            remaining = length
            while remaining > 0:
                chunk = fh.read(min(16384, remaining))
                if not chunk: break
                self.wfile.write(chunk)
                remaining -= len(chunk)
                if mode == "slow":
                    time.sleep(0.25)  # ~64 KiB/s drip

if __name__ == "__main__":
    port = int(sys.argv[1])
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
