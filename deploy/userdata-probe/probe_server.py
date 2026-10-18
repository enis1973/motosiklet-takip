#!/usr/bin/env python3
"""Bounded capture endpoint for the SYNTHETIC USERDATA probe.

It matches the firmware contract in `src/userdata_probe.cpp`
(`requestUrl()` / `exchange()` / `setSyntheticHeader()`), and nothing else:

    GET /probe?run=<digits>&step=<0|1|2|3>
      step 0 = R0 baseline          -> NO X-Moto-Probe header
      step 1 = R1 apply A           -> X-Moto-Probe: A-<run>
      step 2 = R2 overwrite B       -> X-Moto-Probe: B-<run>
      step 3 = R3 after HTTPTERM    -> NO X-Moto-Probe header

Design rules
------------
  * binds 127.0.0.1 ONLY;
  * EXACT path `/probe` (no wildcard, no subpaths, no redirects);
  * the ONLY accepted query is the explicit contract above -- any other key or a
    missing/invalid `run`/`step` is rejected, so the query ban is NOT loosened;
  * a MISSING X-Moto-Probe header is a VALID observation and is RECORDED
    (`probe_present=false, probe_count=0`) -- that is how R0/R3 are matched;
  * ALL `X-Moto-Probe` header instances are read with `get_all`, so
    none / single / double headers stay distinguishable, in order;
  * only values matching `^(A|B)-<run digits>$` are accepted; ONE invalid value
    rejects the whole request (400) and records NOTHING;
  * NO other header, NO body content is ever stored;
  * bounded resources: socket read timeout, a hard cap on concurrent workers
    (extra connections get 503 immediately), and a lock that covers every file
    operation of one record (append + trim);
  * bounded retention: JSONL mode 0600, hard line cap, oldest lines trimmed.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import socketserver
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qsl, urlsplit

BIND_HOST = "127.0.0.1"
PROBE_PATH = "/probe"
PROBE_HEADER = "X-Moto-Probe"

MAX_REQ_LINE_BYTES = 512
MAX_QUERY_BYTES = 256
MAX_HEADERS = 32
MAX_HEADER_BYTES = 4096
MAX_PROBE_HEADERS = 8
MAX_BODY_BYTES = 1024

# --- the EXPLICIT probe contract (see src/userdata_probe.cpp) ---------------
CONTRACT_KEYS = {"run", "step"}
RUN_RE = re.compile(r"^[1-9][0-9]{0,9}$")
STEP_VALUES = {"0", "1", "2", "3"}
PROBE_VALUE_RE = re.compile(r"^[AB]-[1-9][0-9]{0,9}$")

JSON_OK = b'{"ok":true}'


class ProbeError(Exception):
    def __init__(self, code: int, why: str) -> None:
        super().__init__(why)
        self.code = code
        self.why = why


def parse_contract(query: str) -> dict:
    """The narrow, explicit test contract -- never a general query allowance."""
    if not query:
        raise ProbeError(400, "query-contract-missing")
    if len(query.encode("utf-8")) > MAX_QUERY_BYTES:
        raise ProbeError(414, "query-too-long")

    seen: dict = {}
    for key, value in parse_qsl(query, keep_blank_values=True, strict_parsing=False):
        if key not in CONTRACT_KEYS:
            raise ProbeError(400, "query-not-allowed")
        if key in seen:
            raise ProbeError(400, "duplicate-key")
        seen[key] = value

    if set(seen) != CONTRACT_KEYS:
        raise ProbeError(400, "query-contract-incomplete")
    if not RUN_RE.match(seen["run"]):
        raise ProbeError(400, "bad-run")
    if seen["step"] not in STEP_VALUES:
        raise ProbeError(400, "bad-step")
    return seen


class ProbeStore:
    """Append-only JSONL, 0600, hard line cap. ONE lock covers one record."""

    def __init__(self, path: str, max_lines: int, keep_lines: int) -> None:
        if max_lines < 1 or not (1 <= keep_lines < max_lines):
            raise SystemExit("probe: --keep-lines must be >=1 and < --max-lines")
        self.path = path
        self.max_lines = max_lines
        self.keep_lines = keep_lines
        self._lock = threading.Lock()
        parent = os.path.dirname(os.path.abspath(path))
        os.makedirs(parent, mode=0o700, exist_ok=True)
        fd = os.open(self.path, os.O_CREAT | os.O_APPEND | os.O_WRONLY, 0o600)
        os.close(fd)
        try:
            os.chmod(self.path, 0o600)
        except OSError:
            pass

    def append(self, record: dict) -> None:
        # The lock spans the write AND the trim: a concurrent append can never
        # observe a half-trimmed file or leave the line count above the cap.
        with self._lock:
            fd = os.open(self.path, os.O_APPEND | os.O_CREAT | os.O_WRONLY, 0o600)
            try:
                os.write(
                    fd,
                    (json.dumps(record, ensure_ascii=True, sort_keys=True) + "\n").encode(),
                )
            finally:
                os.close(fd)
            self._trim_locked()

    def _trim_locked(self) -> None:
        try:
            with open(self.path, "r", encoding="utf-8", errors="replace") as fh:
                lines = fh.readlines()
        except FileNotFoundError:
            return
        if len(lines) <= self.max_lines:
            return
        kept = lines[-self.keep_lines :]
        tmp = self.path + ".tmp"
        fd = os.open(tmp, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.writelines(kept)
        os.replace(tmp, self.path)

    def line_count(self) -> int:
        with self._lock:
            try:
                with open(self.path, "r", encoding="utf-8", errors="replace") as fh:
                    return sum(1 for _ in fh)
            except FileNotFoundError:
                return 0


class Handler(BaseHTTPRequestHandler):
    server_version = "moto-probe/2"
    sys_version = ""
    protocol_version = "HTTP/1.1"

    def setup(self) -> None:
        # Bounded read: a slow/incomplete client cannot pin a worker forever.
        # `timeout` is a documented StreamRequestHandler attribute; setattr keeps
        # the static checker calm (it is a ClassVar in the typeshed stubs).
        setattr(self, "timeout", getattr(self.server, "read_timeout", 5.0))
        super().setup()

    def log_message(self, fmt: str, *args) -> None:  # noqa: A003
        return  # the default stderr log is DISABLED (it would echo the request)

    def _send(self, code: int, payload: bytes) -> None:
        try:
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(payload)
        except OSError:
            pass  # peer already gone: nothing to record either way
        self.close_connection = True

    def _fail(self, code: int, why: str) -> None:
        self._send(code, json.dumps({"ok": False, "why": why}).encode())

    def _process(self, method: str) -> None:
        if len(getattr(self, "raw_requestline", b"") or b"") > MAX_REQ_LINE_BYTES:
            self._fail(414, "request-line-too-long")
            return

        parts = urlsplit(self.path)
        if parts.path != PROBE_PATH:
            self._fail(404, "not-the-probe-path")
            return
        if method not in ("GET", "POST"):
            self._fail(405, "method-not-allowed")
            return

        try:
            header_items = list(self.headers.items())
            probe_values = list(self.headers.get_all(PROBE_HEADER) or [])
        except Exception:
            self._fail(400, "malformed-headers")
            return

        if len(header_items) > MAX_HEADERS:
            self._fail(400, "too-many-headers")
            return
        if sum(len(k) + len(v) + 4 for k, v in header_items) > MAX_HEADER_BYTES:
            self._fail(400, "header-bytes-exceeded")
            return
        if len(probe_values) > MAX_PROBE_HEADERS:
            self._fail(400, "too-many-probe-headers")
            return

        # An ABSENT header is a legitimate observation (R0/R3). A present but
        # malformed one is NOT: the whole request is refused and nothing is kept.
        for value in probe_values:
            if not PROBE_VALUE_RE.match(value):
                self._fail(400, "probe-header-format")
                return

        try:
            contract = parse_contract(parts.query)
        except ProbeError as exc:
            self._fail(exc.code, exc.why)
            return

        body_bytes = 0
        if method == "POST":
            raw_len = self.headers.get("Content-Length") or "0"
            try:
                content_length = int(raw_len)
            except ValueError:
                self._fail(400, "bad-content-length")
                return
            if content_length < 0 or content_length > MAX_BODY_BYTES:
                self._fail(413, "body-too-large")
                return
            if content_length:
                try:
                    body = self.rfile.read(content_length)
                except (OSError, TimeoutError):
                    self._fail(408, "body-incomplete")
                    return
                if len(body) != content_length:
                    # A SHORT body is never a success and is never recorded.
                    self._fail(408, "body-incomplete")
                    return
                body_bytes = len(body)  # the CONTENT is discarded, only the size

        record = {
            "ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "method": method,
            "path": PROBE_PATH,
            "peer": self.client_address[0],
            "run": contract["run"],
            "step": contract["step"],
            # none / single / double stay DISTINGUISHABLE, in arrival order
            "probe_present": bool(probe_values),
            "probe_count": len(probe_values),
            "probe_values": probe_values,
            "body_bytes": body_bytes,
        }
        try:
            self.server.store.append(record)  # type: ignore[attr-defined]
        except OSError:
            self._fail(413, "store-write-failed")
            return
        self._send(200, JSON_OK)

    def do_GET(self) -> None:  # noqa: N802
        self._process("GET")

    def do_POST(self) -> None:  # noqa: N802
        self._process("POST")

    # Every other verb reaches the same gate (405), never a base-class 501.
    def do_HEAD(self) -> None:  # noqa: N802
        self._process("HEAD")

    def do_PUT(self) -> None:  # noqa: N802
        self._process("PUT")

    def do_DELETE(self) -> None:  # noqa: N802
        self._process("DELETE")

    def do_PATCH(self) -> None:  # noqa: N802
        self._process("PATCH")

    def do_OPTIONS(self) -> None:  # noqa: N802
        self._process("OPTIONS")


class BoundedServer(ThreadingHTTPServer):
    """Thread-per-connection with a HARD worker cap and a read timeout."""

    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, handler, max_workers: int = 8, read_timeout: float = 5.0):
        self._sem = threading.BoundedSemaphore(max(1, max_workers))
        self.read_timeout = float(read_timeout)
        super().__init__(addr, handler)
        self.request_queue_size = max(8, max(1, max_workers) * 2)

    def process_request(self, request, client_address):
        if not self._sem.acquire(blocking=False):
            # Saturated: refuse FAST instead of piling up threads. The client
            # sees 503 and the connection is closed; nothing is recorded.
            try:
                # `request` is a socket at runtime.
                getattr(request, "sendall")(
                    b"HTTP/1.1 503 Service Unavailable\r\n"
                    b"Content-Length: 0\r\nConnection: close\r\n\r\n"
                )
            except OSError:
                pass
            socketserver.TCPServer.shutdown_request(self, request)
            return
        try:
            threading.Thread(
                target=self._serve, args=(request, client_address), daemon=True
            ).start()
        except RuntimeError:
            self._sem.release()
            socketserver.TCPServer.shutdown_request(self, request)

    def _serve(self, request, client_address):
        try:
            self.process_request_thread(request, client_address)
        finally:
            self._sem.release()


def make_server(port: int, store: "ProbeStore", max_workers: int = 8,
                read_timeout: float = 5.0) -> BoundedServer:
    httpd = BoundedServer((BIND_HOST, port), Handler, max_workers, read_timeout)
    setattr(httpd, "store", store)
    return httpd


def main(argv) -> int:
    ap = argparse.ArgumentParser(description="bounded synthetic USERDATA probe")
    ap.add_argument("--port", type=int, default=18099)
    ap.add_argument("--data-dir", default="probe-data")
    ap.add_argument("--log-name", default="probe.jsonl")
    ap.add_argument("--max-lines", type=int, default=400)
    ap.add_argument("--keep-lines", type=int, default=200)
    ap.add_argument("--max-workers", type=int, default=8)
    ap.add_argument("--read-timeout", type=float, default=5.0)
    args = ap.parse_args(argv)

    if not (1 <= args.port <= 65535):
        print("probe: --port out of range", file=sys.stderr)
        return 2

    store = ProbeStore(
        os.path.join(args.data_dir, args.log_name), args.max_lines, args.keep_lines
    )
    try:
        httpd = make_server(args.port, store, args.max_workers, args.read_timeout)
    except OSError as exc:
        print(f"probe: cannot bind {BIND_HOST}:{args.port}: {exc}", file=sys.stderr)
        return 3

    print(
        f"probe: listening on http://{BIND_HOST}:{args.port}{PROBE_PATH}?run=..&step=.. "
        f"log={store.path} max_lines={args.max_lines} workers={args.max_workers} "
        f"read_timeout={args.read_timeout}s",
        file=sys.stderr,
    )
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
