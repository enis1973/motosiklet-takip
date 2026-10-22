#!/usr/bin/env python3
"""Loopback-only, POSITIONLESS health receiver -- prepared locally, NOT deployed.

Purpose
-------
Accept the device's health report (the query built by
`healthreport::buildQuery()` in src/health_report.cpp) WITHOUT accepting any
position, and keep the two clocks strictly apart:

  * `server_received_utc`  -- the SERVER's receive time (authoritative contact);
  * `device_utc`           -- the device's own UTC, labelled `device_reported`;
  * `device_last_position_utc` -- the device's OWN last successful send time,
                                  labelled `device_reported` (or `absent`).
    It is NEVER derived from `utc`, never inferred from a request, and never
    filled from Traccar/the Traccar DB.

Safety posture (see README.md)
------------------------------
  * binds 127.0.0.1 ONLY, and additionally rejects any non-loopback peer;
  * AUTH MODE DEFAULTS TO `closed`: every request is answered 403 and NOTHING is
    stored, so no externally-open acceptance path exists by accident;
  * AUTH IS PER DEVICE and uses exactly ONE `X-Moto-Auth` header: a MISSING,
    WRONG, OVERSIZED, DUPLICATED or unknown-device credential is refused with the
    same 403 body, and the presented value is compared CONSTANT TIME against a
    stored SHA-256 digest (an unknown id still performs one comparison, so the
    response is not a timing oracle for which ids exist);
  * REVOCATION / RENEWAL is explicit and restart-free: rewrite the credential
    file, then SIGHUP (`systemctl reload moto-health`). A reload that cannot read
    the file KEEPS the previous map -- it never degrades to "accept everything";
  * request/error logging is VALUE-FREE: only fixed lines reach stderr, so neither
    the query nor the credential can end up in journald or in a Caddy log;
  * the credential (when a credential file is used) travels in a HEADER, never in
    the URL/query; an auth-looking query key is REJECTED;
  * the credential is never written to a log and never echoed in a response; the
    on-disk credential file holds SHA-256 digests, not plaintext tokens;
  * position-bearing keys are REJECTED (400) -- the endpoint is positionless;
  * unknown keys are REJECTED, so a future device field cannot slide in silently;
  * no redirects are ever produced (200/400/403/404/405/413/414 only);
  * bounded log: JSONL, mode 0600, hard line cap with oldest-line trimming.
"""

from __future__ import annotations

import argparse
import hashlib
import hmac
import json
import os
import re
import signal
import socketserver
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Dict, Optional, Tuple
from urllib.parse import parse_qsl, urlsplit

BIND_HOST = "127.0.0.1"
HEALTH_PATH = "/health"
AUTH_HEADER = "X-Moto-Auth"

MAX_REQ_LINE_BYTES = 2048
MAX_QUERY_BYTES = 2048
MAX_HEADERS = 32
MAX_HEADER_BYTES = 4096
MAX_AUTH_BYTES = 128
MAX_VALUE_BYTES = 64

# Device id: EXACTLY the serializer's limit and character set. `health_report`
# allows up to kMaxIdLen == 64 characters, and `urlEncode()` leaves the RFC 3986
# unreserved set (ALPHA / DIGIT / "-" / "." / "_" / "~") unencoded -- so those are
# the only characters that can arrive here verbatim. They are also filename-safe.
ID_RE = re.compile(r"^[A-Za-z0-9._~-]{1,64}$")
# The credential file holds SHA-256 digests ONLY: exactly 64 hex characters.
DIGEST_RE = re.compile(r"^[0-9a-f]{64}$")
# A fixed dummy digest so an UNKNOWN device still performs one constant-time
# comparison instead of returning early.
ABSENT_DIGEST = "0" * 64
# Values are the DECODED device fields. `urlEncode()` percent-encodes everything
# outside the unreserved set, so AFTER decoding a legitimate field can hold ANY
# printable ASCII character -- `fw` is "Oct 16 2026 19:39:16" (spaces, colons) and
# a short reason may contain "(", ")", "=", "'", "&" or "/" (e.g. "HTTP 500
# (timeout)"). Control characters (log injection), '"' and "\" stay forbidden.
# The KEY set is still a closed whitelist; this only widens VALUE characters.
VALUE_RE = re.compile(r"^[ !#-\[\]-~]{0,64}$")

# Keys the device serializer may send (health_report.cpp:225-272) plus the two
# DEVICE-REPORTED time keys this service adds (`lp`, `lp_http`). Anything else is
# rejected -- the whitelist is the contract.
REQUIRED_KEYS = {"v", "id"}
ALLOWED_KEYS = {
    "v", "id", "fw", "boot", "up", "utc", "utc_proj", "health", "hreason", "err",
    "qc", "fix", "sats", "hdop", "pdop", "fix_age_s", "send_age_s", "net_age_s",
    "tls_age_s", "q", "qp", "qs", "qd", "att", "sent", "fail", "http", "net",
    "nm", "tls", "hr", "hr_att", "hr_sent", "hr_fail", "hr_last", "batt", "bpct",
    "bmv", "lp", "lp_http",
}
# Auth must never ride in the URL: these keys are refused outright.
FORBIDDEN_QUERY_KEYS = {
    "token", "auth", "k", "key", "apikey", "api_key", "secret", "password",
    "passwd", "sig", "signature",
}
# The endpoint is POSITIONLESS: a coordinate/location key can never be accepted.
POSITION_KEYS = {
    "lat", "lon", "lng", "latd", "lond", "latitude", "longitude", "alt", "altitude",
    "speed", "bearing", "course", "hdop_pos", "position", "pos", "loc",
}

JSON_OK = b'{"ok":true}'


def _write_stderr(text: str) -> None:
    """One fixed, VALUE-FREE log line; a broken stderr must never break a request."""
    try:
        sys.stderr.write(text)
        sys.stderr.flush()
    except (OSError, ValueError):
        pass


class AuthError(Exception):
    def __init__(self, code: int, why: str) -> None:
        super().__init__(why)
        self.code = code
        self.why = why


class Credentials:
    """`id <sha256-hex>` lines, mode 0600. No plaintext credential on disk.

    Revocation and renewal are EXPLICIT: rewrite the file and reload (SIGHUP).
    The map is rebuilt into a NEW dict and swapped atomically, so a request never
    sees a half-loaded file; if the file cannot be read the PREVIOUS map is kept.
    """

    def __init__(self, path: Optional[str]) -> None:
        self.path = path
        self._by_id: Dict[str, str] = {}
        if path:
            self.reload()

    def reload(self) -> bool:
        """Rebuild the map. Returns False (old map KEPT) on any read problem."""
        if not self.path:
            return False
        fresh: Dict[str, str] = {}
        try:
            with open(self.path, "r", encoding="utf-8") as fh:
                for line in fh:
                    line = line.strip()
                    if not line or line.startswith("#"):
                        continue
                    parts = line.split()
                    if len(parts) != 2 or not ID_RE.match(parts[0]):
                        continue
                    # Digests ONLY, 64 hex chars: a truncated or typo'd value is
                    # ignored (fail closed) instead of half-working.
                    if not DIGEST_RE.match(parts[1].lower()):
                        continue
                    fresh[parts[0]] = parts[1].lower()
        except (OSError, UnicodeDecodeError):
            return False
        self._by_id = fresh  # atomic swap: readers see the old or the new map
        return True

    def check(self, device_id: str, presented: str) -> bool:
        # CONSTANT TIME, and the SAME work for an unknown device: the fixed dummy
        # digest keeps "unknown id" and "wrong token" indistinguishable.
        stored = self._by_id.get(device_id) or ABSENT_DIGEST
        digest = hashlib.sha256(presented.encode("utf-8", "replace")).hexdigest()
        matched = hmac.compare_digest(stored, digest)
        return matched and stored != ABSENT_DIGEST


class Store:
    """Per-device JSONL with a hard cap + an atomic `state.json` snapshot."""

    def __init__(self, data_dir: str, max_lines: int, keep_lines: int) -> None:
        if max_lines < 1 or not (1 <= keep_lines < max_lines):
            raise SystemExit("health: --keep-lines must be >=1 and < --max-lines")
        self.dir = data_dir
        self.max_lines = max_lines
        self.keep_lines = keep_lines
        # ONE lock per store: a record's append, trim and state write are a single
        # critical section, so concurrent requests can never interleave them.
        self._lock = threading.Lock()
        os.makedirs(self.dir, mode=0o700, exist_ok=True)

    def _path(self, device_id: str) -> str:
        return os.path.join(self.dir, f"health-{device_id}.jsonl")

    def append(self, device_id: str, record: dict) -> None:
        # The lock spans write + trim + state: no half-trimmed file is observable
        # and the line count can never settle above the cap.
        with self._lock:
            path = self._path(device_id)
            fd = os.open(path, os.O_CREAT | os.O_APPEND | os.O_WRONLY, 0o600)
            try:
                os.write(
                    fd,
                    (json.dumps(record, ensure_ascii=True, sort_keys=True) + "\n").encode(),
                )
            finally:
                os.close(fd)
            try:
                os.chmod(path, 0o600)
            except OSError:
                pass
            self._trim(path)
            self._write_state(device_id, record)

    def _trim(self, path: str) -> None:
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as fh:
                lines = fh.readlines()
        except FileNotFoundError:
            return
        if len(lines) <= self.max_lines:
            return
        kept = lines[-self.keep_lines :]
        tmp = path + ".tmp"
        fd = os.open(tmp, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.writelines(kept)
        os.replace(tmp, path)

    def _write_state(self, device_id: str, record: dict) -> None:
        state = {
            "device_id": device_id,
            "last_contact_utc": record["server_received_utc"],
            "last_contact_source": "server_received",
            "last_position_utc": record["device_last_position_utc"]["value"],
            "last_position_source": record["device_last_position_utc"]["source"],
            "last_position_http": record["device_last_position_utc"]["http"],
            "device_utc": record["device_utc"],
            "updated_utc": record["server_received_utc"],
        }
        path = os.path.join(self.dir, f"state-{device_id}.json")
        tmp = path + ".tmp"
        fd = os.open(tmp, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(state, fh, ensure_ascii=True, sort_keys=True)
        os.replace(tmp, path)


def parse_and_validate(query: str) -> Dict[str, str]:
    """Whitelist + positionless + credential-leak + size/format validation."""
    if len(query.encode("utf-8")) > MAX_QUERY_BYTES:
        raise AuthError(414, "query-too-long")

    pairs = parse_qsl(query, keep_blank_values=True, strict_parsing=False)
    if not pairs:
        raise AuthError(400, "empty-query")

    seen: Dict[str, str] = {}
    for key, value in pairs:
        if key in FORBIDDEN_QUERY_KEYS:
            raise AuthError(400, "auth-in-query")
        if key in POSITION_KEYS:
            raise AuthError(400, "position-not-allowed")
        if key not in ALLOWED_KEYS:
            raise AuthError(400, "unknown-key")
        if key in seen:
            raise AuthError(400, "duplicate-key")
        if len(value.encode("utf-8")) > MAX_VALUE_BYTES:
            raise AuthError(413, "value-too-long")
        if not VALUE_RE.match(value):
            raise AuthError(400, "bad-value")
        seen[key] = value

    missing = REQUIRED_KEYS - set(seen)
    if missing:
        raise AuthError(400, "missing-key")
    if seen["v"] != "1":
        raise AuthError(400, "unsupported-schema")
    if not ID_RE.match(seen["id"]):
        raise AuthError(400, "bad-id")
    return seen


def build_record(device_id: str, params: Dict[str, str], now_epoch: int) -> dict:
    """Two clocks, kept APART and labelled; position time is device-reported only."""
    lp = params.get("lp")
    utc = params.get("utc")
    utc_absent = utc in (None, "", "unknown")
    record = {
        "server_received_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(now_epoch)),
        "server_received_epoch": now_epoch,
        "device_id": device_id,
        "schema": int(params["v"]),
        # The device's own clock: ACCEPTED AS A CLAIM, never as the contact time.
        # When it is missing it is labelled `absent` -- NEVER filled in from the
        # server clock or inferred from the request.
        "device_utc": {
            "value": None if utc_absent else utc,
            "projected": (not utc_absent) and params.get("utc_proj") == "1",
            "source": "absent" if utc_absent else "device_reported",
        },
        "device_last_position_utc": {
            "value": lp if lp not in (None, "", "unknown") else None,
            "http": params.get("lp_http"),
            "source": "device_reported" if lp not in (None, "", "unknown") else "absent",
        },
        "metrics": {
            k: v for k, v in params.items() if k not in {"v", "id", "utc", "lp", "lp_http"}
        },
    }
    return record


class Handler(BaseHTTPRequestHandler):
    server_version = "moto-health/2"
    sys_version = ""
    protocol_version = "HTTP/1.1"

    def setup(self) -> None:
        # Bounded read: a slow/incomplete client cannot pin a worker forever.
        setattr(self, "timeout", getattr(self.server, "read_timeout", 5.0))
        super().setup()

    def log_message(self, fmt: str, *args) -> None:  # noqa: A003
        # The default stderr access log is DISABLED: it would echo the query.
        return

    def log_error(self, fmt: str, *args) -> None:  # noqa: A003
        # A FIXED line: the stock implementation interpolates request data, and
        # X-Moto-Auth must never reach a log even when parsing fails.
        _write_stderr("health: request-error\n")

    def _send(self, code: int, payload: bytes) -> None:
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(payload)
        self.close_connection = True

    def _fail(self, code: int, why: str) -> None:
        # Fixed tokens only: nothing from the request is echoed back.
        self._send(code, json.dumps({"ok": False, "why": why}).encode())

    def _process(self, method: str) -> None:
        server = self.server
        # Runtime attributes installed by make_server(); getattr keeps the static
        # checker calm without changing behaviour.
        auth_mode = getattr(server, "auth_mode", "closed")
        credentials = getattr(server, "credentials", None)
        store = getattr(server, "store", None)
        if len(getattr(self, "raw_requestline", b"") or b"") > MAX_REQ_LINE_BYTES:
            self._fail(414, "request-line-too-long")
            return
        if self.client_address[0] not in ("127.0.0.1", "::1"):
            self._fail(403, "loopback-only")
            return
        if method != "GET":
            self._fail(405, "method-not-allowed")
            return

        parts = urlsplit(self.path)
        if parts.path != HEALTH_PATH:
            self._fail(404, "not-the-health-path")
            return

        try:
            header_items = list(self.headers.items())
        except Exception:
            self._fail(400, "malformed-headers")
            return
        if len(header_items) > MAX_HEADERS:
            self._fail(400, "too-many-headers")
            return
        if sum(len(k) + len(v) + 4 for k, v in header_items) > MAX_HEADER_BYTES:
            self._fail(400, "header-bytes-exceeded")
            return

        # FAIL CLOSED: in `closed` mode nothing is accepted at all.
        if auth_mode == "closed":
            self._fail(403, "auth-not-configured")
            return

        # EXACTLY ONE X-Moto-Auth header. Two headers (even with the same value)
        # are AMBIGUOUS -- neither we nor a proxy can tell which one is meant --
        # so they are REFUSED rather than silently collapsed to the first.
        presented_values = self.headers.get_all(AUTH_HEADER) or []
        if len(presented_values) > 1:
            self._fail(403, "auth-duplicate")
            return
        presented = (presented_values[0] if presented_values else "") or ""
        if not presented:
            self._fail(403, "auth-missing")
            return
        if len(presented.encode("utf-8", "replace")) > MAX_AUTH_BYTES:
            self._fail(403, "auth-too-long")
            return

        try:
            params = parse_and_validate(parts.query)  # may raise AuthError
        except AuthError as exc:
            self._fail(exc.code, exc.why)
            return

        device_id = params["id"]
        if credentials is None or store is None:
            self._fail(403, "auth-not-configured")
            return
        if not credentials.check(device_id, presented):
            # Same answer for "unknown device" and "bad credential": no oracle.
            self._fail(403, "auth-rejected")
            return

        record = build_record(device_id, params, int(time.time()))
        try:
            store.append(device_id, record)
        except OSError:
            self._fail(413, "store-write-failed")
            return
        self._send(200, JSON_OK)

    def do_GET(self) -> None:  # noqa: N802
        self._process("GET")

    def do_POST(self) -> None:  # noqa: N802
        self._process("POST")

    def do_HEAD(self) -> None:  # noqa: N802
        self._process("HEAD")

    def do_PUT(self) -> None:  # noqa: N802
        self._process("PUT")

    def do_DELETE(self) -> None:  # noqa: N802
        self._process("DELETE")


class BoundedServer(ThreadingHTTPServer):
    """Thread-per-connection with a HARD worker cap and a read timeout."""

    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, handler, max_workers: int = 8, read_timeout: float = 5.0):
        self._sem = threading.BoundedSemaphore(max(1, max_workers))
        self.read_timeout = float(read_timeout)
        super().__init__(addr, handler)
        self.request_queue_size = max(8, max(1, max_workers) * 2)

    def handle_error(self, request, client_address):
        # The stock implementation prints a full traceback to stderr. Only the
        # exception TYPE is written: no message, no request line, no header value,
        # so a failing request cannot leak the credential into the journal.
        exc = sys.exc_info()[0]
        _write_stderr(
            "health: request-failed type=" + getattr(exc, "__name__", "Unknown") + "\n"
        )

    def process_request(self, request, client_address):
        if not self._sem.acquire(blocking=False):
            # Saturated: refuse FAST (503) instead of piling up threads.
            try:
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


def make_server(port: int, auth_mode: str, credentials: Credentials, store: Store,
                max_workers: int = 8, read_timeout: float = 5.0):
    httpd = BoundedServer((BIND_HOST, port), Handler, max_workers, read_timeout)
    setattr(httpd, "auth_mode", auth_mode)
    setattr(httpd, "credentials", credentials)
    setattr(httpd, "store", store)
    return httpd


def _reload_credentials_and_report(creds: Credentials) -> bool:
    """Reload and say PLAINLY whether the new file took effect.

    A failed reload is NEVER reported as a success: `systemctl reload` still exits
    0 (a SIGHUP cannot fail a unit), so the only truthful signal the operator gets
    is this line -- it must state that the REVOCATION did not happen and that the
    OLD credentials are still being accepted.
    """
    ok = creds.reload()
    if ok:
        _write_stderr("health: credentials reload ok\n")
        return True
    _write_stderr(
        "health: CREDENTIAL RELOAD FAILED -- REVOCATION NOT APPLIED; "
        "previous credentials are STILL IN FORCE (fix the file, then reload again)\n"
    )
    return False


def _install_sighup_reload(creds: Credentials) -> None:
    """SIGHUP = reload the credential file (revocation / renewal, no restart)."""
    sighup = getattr(signal, "SIGHUP", None)  # not defined on Windows
    if sighup is None:
        return

    def _on_sighup(signum, frame) -> None:
        _reload_credentials_and_report(creds)

    try:
        signal.signal(sighup, _on_sighup)
    except (ValueError, OSError):
        pass


def main(argv) -> int:
    ap = argparse.ArgumentParser(description="loopback-only positionless health receiver")
    ap.add_argument("--port", type=int, default=18098)
    ap.add_argument("--data-dir", default="health-data")
    ap.add_argument("--auth-mode", choices=("closed", "credential-file"), default="closed")
    ap.add_argument("--credential-file", default="")
    ap.add_argument("--max-lines", type=int, default=2000)
    ap.add_argument("--keep-lines", type=int, default=1000)
    ap.add_argument("--max-workers", type=int, default=8)
    ap.add_argument("--read-timeout", type=float, default=5.0)
    args = ap.parse_args(argv)

    if args.auth_mode == "credential-file" and not args.credential_file:
        print("health: --auth-mode credential-file needs --credential-file", file=sys.stderr)
        return 2

    creds = Credentials(args.credential_file or None)
    _install_sighup_reload(creds)
    store = Store(args.data_dir, args.max_lines, args.keep_lines)
    try:
        httpd = make_server(args.port, args.auth_mode, creds, store,
                            args.max_workers, args.read_timeout)
    except OSError as exc:
        print(f"health: cannot bind {BIND_HOST}:{args.port}: {exc}", file=sys.stderr)
        return 3

    print(
        f"health: listening on http://{BIND_HOST}:{args.port}{HEALTH_PATH} "
        f"auth_mode={args.auth_mode} data={args.data_dir}",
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
