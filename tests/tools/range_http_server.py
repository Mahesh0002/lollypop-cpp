#!/usr/bin/env python3
"""Range-capable HTTP server for streaming prototypes and tests (APP-1).

Usage: range_http_server.py <port> <directory> [--no-range]
Serves files from <directory> with HTTP Range support (206) unless
--no-range is given, in which case Range is ignored (200).
"""
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

DIRECTORY = Path(".")
NO_RANGE = False


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):  # keep test output clean
        sys.stderr.write("[range-server] %s\n" % (fmt % args))

    def do_GET(self):
        self.handle_range(head_only=False)

    def do_HEAD(self):
        self.handle_range(head_only=True)

    def handle_range(self, head_only):
        rel = self.path.lstrip("/").split("?")[0]
        target = (DIRECTORY / rel).resolve()
        if DIRECTORY.resolve() not in target.parents and target != DIRECTORY.resolve():
            self.send_response(403)
            self.end_headers()
            return
        if not target.is_file():
            self.send_response(404)
            self.end_headers()
            return
        size = target.stat().st_size
        range_header = self.headers.get("Range", "")
        start, end = 0, size - 1
        status = 200
        if range_header.startswith("bytes=") and not NO_RANGE:
            spec = range_header[6:].split(",")[0]
            first, _, last = spec.partition("-")
            try:
                if first:
                    start = int(first)
                if last:
                    end = int(last)
            except ValueError:
                self.send_response(416)
                self.send_header("Content-Range", f"bytes */{size}")
                self.end_headers()
                return
            if start > end or start >= size:
                self.send_response(416)
                self.send_header("Content-Range", f"bytes */{size}")
                self.end_headers()
                return
            end = min(end, size - 1)
            status = 206
        length = end - start + 1
        self.send_response(status)
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(length))
        self.send_header("Content-Type", "audio/flac")
        if status == 206:
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        self.end_headers()
        if head_only:
            return
        with target.open("rb") as fh:
            fh.seek(start)
            remaining = length
            while remaining > 0:
                chunk = fh.read(min(65536, remaining))
                if not chunk:
                    break
                try:
                    self.wfile.write(chunk)
                except (BrokenPipeError, ConnectionResetError):
                    return
                remaining -= len(chunk)


def main():
    global DIRECTORY, NO_RANGE
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    port = int(args[0])
    DIRECTORY = Path(args[1])
    NO_RANGE = "--no-range" in args
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"listening on 127.0.0.1:{port} dir={DIRECTORY} no_range={NO_RANGE}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
