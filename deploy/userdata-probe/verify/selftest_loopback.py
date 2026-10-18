#!/usr/bin/env python3
"""Local (hardware-free, server-free) self-test of the synthetic USERDATA probe.

Starts the REAL handler in-process on an ephemeral loopback port and checks the
contract that matches `src/userdata_probe.cpp` (`requestUrl()`, `exchange()`,
`setSyntheticHeader()`):

  * EXACT path `/probe`, exact query `run=<digits>&step=<0|1|2|3>`;
  * a MISSING X-Moto-Probe header is a VALID observation and IS recorded
    (that is how R0 baseline and R3-after-HTTPTERM are matched);
  * single and DOUBLE headers are counted/kept in order (`get_all`);
  * one malformed value rejects the whole request (400) and records NOTHING;
  * arbitrary query keys stay forbidden (the ban is not loosened);
  * no redirect; 404 for look-alike paths; 405 for other verbs; 413 large body;
  * concurrent appends never lose a record and never leave the log above the cap;
  * a slow/incomplete POST is NOT recorded, releases its worker, and a normal
    request still completes.

Nothing is installed and nothing leaves 127.0.0.1.
"""

from __future__ import annotations

import http.client
import importlib.util
import json
import os
import socket
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
MODULE_PATH = os.path.join(os.path.dirname(HERE), "probe_server.py")


def load_probe_module():
    spec = importlib.util.spec_from_file_location("probe_server", MODULE_PATH)
    if spec is None or spec.loader is None:
        raise SystemExit("selftest: cannot load probe_server.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


MOD = load_probe_module()
FAILURES: list[str] = []


def check(label: str, expected, actual) -> None:
    ok = expected == actual
    print(("  OK   " if ok else "  FAIL ") + f"{label} -> {actual} (expected {expected})")
    if not ok:
        FAILURES.append(label)


class Harness:
    def __init__(self, max_lines=1000, keep_lines=500, max_workers=8, read_timeout=5.0):
        self.tmp = tempfile.mkdtemp()
        self.store = MOD.ProbeStore(
            os.path.join(self.tmp, "probe.jsonl"), max_lines, keep_lines
        )
        self.httpd = MOD.make_server(0, self.store, max_workers, read_timeout)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()

    def request(self, path, method="GET", header_pairs=None, body=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        try:
            conn.putrequest(method, path)
            conn.putheader("Host", f"127.0.0.1:{self.port}")
            for key, value in header_pairs or []:
                conn.putheader(key, value)
            if body is not None:
                conn.putheader("Content-Length", str(len(body)))
            conn.endheaders()
            if body is not None:
                conn.send(body)
            resp = conn.getresponse()
            payload = resp.read()
            return resp.status, payload
        finally:
            conn.close()

    def records(self):
        if not os.path.exists(self.store.path):
            return []
        with open(self.store.path, "r", encoding="utf-8") as fh:
            return [json.loads(line) for line in fh.read().splitlines() if line.strip()]


def section(title: str) -> None:
    print(f"\n== {title} ==")


def main() -> int:
    h = Harness()
    try:
        section("1) exact path + contract, missing header is an OBSERVATION (R0/R3)")
        code, _ = h.request("/probe?run=7&step=0")
        check("GET step=0 (no header)", 200, code)
        rec = h.records()[-1]
        check("step 0 probe_present", False, rec["probe_present"])
        check("step 0 probe_count", 0, rec["probe_count"])
        check("step 0 probe_values", [], rec["probe_values"])
        check("step 0 run/step", ("7", "0"), (rec["run"], rec["step"]))

        section("2) single and DOUBLE headers stay distinguishable, in order")
        code, _ = h.request(
            "/probe?run=7&step=1", header_pairs=[("X-Moto-Probe", "A-7")]
        )
        check("step=1 single header", 200, code)
        rec = h.records()[-1]
        check("single count", 1, rec["probe_count"])
        check("single values", ["A-7"], rec["probe_values"])

        code, _ = h.request(
            "/probe?run=7&step=2",
            header_pairs=[("X-Moto-Probe", "A-7"), ("X-Moto-Probe", "B-7")],
        )
        check("duplicate headers accepted", 200, code)
        rec = h.records()[-1]
        check("duplicate count", 2, rec["probe_count"])
        check("duplicate order", ["A-7", "B-7"], rec["probe_values"])

        section("3) malformed values reject the whole request and record NOTHING")
        before = len(h.records())
        check("bad value", 400, h.request(
            "/probe?run=7&step=1",
            header_pairs=[("X-Moto-Probe", "not-a-probe")])[0])
        check("mixed valid+invalid", 400, h.request(
            "/probe?run=7&step=1",
            header_pairs=[("X-Moto-Probe", "A-7"), ("X-Moto-Probe", "nope")])[0])
        check("nothing recorded", before, len(h.records()))

        section("4) the query ban is NOT loosened: only run+step")
        for path, expected in (
            ("/probe", 400),
            ("/probe?run=7", 400),
            ("/probe?step=1", 400),
            ("/probe?run=0&step=1", 400),
            ("/probe?run=7&step=9", 400),
            ("/probe?x=1", 400),
            ("/probe?run=7&step=1&token=abc", 400),
            ("/probe?run=7&step=1&run=7", 400),
            ("/probe/bad?run=7&step=1", 404),
            ("/probe2?run=7&step=1", 404),
        ):
            check(f"{path}", expected, h.request(path)[0])

        section("5) verbs and body limits")
        check("PUT", 405, h.request("/probe?run=8&step=1", method="PUT")[0])
        code, _ = h.request(
            "/probe?run=8&step=1", method="POST",
            header_pairs=[("X-Moto-Probe", "A-8")], body=b"abcd",
        )
        check("POST small body", 200, code)
        rec = h.records()[-1]
        check("POST body_bytes", 4, rec["body_bytes"])
        check("body content never stored", False, any(x in json.dumps(rec) for x in ("abcd",)))

        check("POST oversized body", 413, h.request(
            "/probe?run=8&step=1", method="POST",
            header_pairs=[("X-Moto-Probe", "A-8")], body=b"B" * 2048)[0])
    finally:
        h.close()

    section("6) concurrent appends: no lost record")
    hc = Harness(max_lines=1000, keep_lines=500, max_workers=6)
    try:
        errors: list[str] = []

        def worker(n: int) -> None:
            for i in range(8):
                code, _ = hc.request(f"/probe?run={n}&step=0")
                if code != 200:
                    errors.append(f"run={n} i={i} -> {code}")

        threads = [threading.Thread(target=worker, args=(n,)) for n in range(1, 7)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        check("no failed request", [], errors)
        check("exactly 48 records", 48, len(hc.records()))
    finally:
        hc.close()

    section("7) concurrent appends never leave the log above the cap")
    ht = Harness(max_lines=15, keep_lines=8, max_workers=6)
    try:
        def burst() -> None:
            for _ in range(10):
                ht.request("/probe?run=9&step=0")

        threads = [threading.Thread(target=burst) for _ in range(6)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        lines = len(ht.records())
        check("cap respected after burst", True, 1 <= lines <= 15)
    finally:
        ht.close()

    section("8) slow/incomplete POST is not recorded and releases its worker")
    hs = Harness(max_lines=100, keep_lines=50, max_workers=2, read_timeout=0.8)
    try:
        sock = socket.create_connection(("127.0.0.1", hs.port), timeout=5)
        sock.sendall(
            b"POST /probe?run=5&step=1 HTTP/1.1\r\n"
            b"Host: 127.0.0.1\r\n"
            b"X-Moto-Probe: A-5\r\n"
            b"Content-Length: 100\r\n\r\n"
        )  # ...and NOTHING else: the body never arrives
        # While that worker is stuck, a NORMAL request must still be served.
        started = time.time()
        code, _ = hs.request("/probe?run=6&step=0")
        elapsed = time.time() - started
        check("normal request during a stuck one", 200, code)
        check("normal request was not blocked", True, elapsed < 3.0)
        time.sleep(1.2)  # let the read timeout fire
        recorded_runs = [r["run"] for r in hs.records()]
        check("incomplete request NOT recorded", False, "5" in recorded_runs)
        check("normal request WAS recorded", True, "6" in recorded_runs)
        sock.close()
    finally:
        hs.close()

    print("")
    print("SELFTEST_RESULT=" + ("PASS" if not FAILURES else "FAIL: " + ", ".join(FAILURES)))
    return 0 if not FAILURES else 1


if __name__ == "__main__":
    raise SystemExit(main())
