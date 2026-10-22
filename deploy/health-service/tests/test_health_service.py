#!/usr/bin/env python3
"""Host tests for the loopback-only positionless health receiver.

These are HOST tests: they start the real handler on an ephemeral loopback port.
They prove the LOCAL contract only -- they are NOT modem, TLS, server or
Caddy evidence, and they do not claim that any device traffic was accepted.

Run:  python -m unittest discover -s deploy/health-service/tests -v
"""

from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import os
import socket
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
MODULE_PATH = os.path.join(os.path.dirname(HERE), "health_service.py")

TOKEN = "synthetic-credential-1"
OTHER_TOKEN = "synthetic-credential-2"
DEVICE = "tuareg660-01"


def load_module():
    spec = importlib.util.spec_from_file_location("health_service", MODULE_PATH)
    if spec is None or spec.loader is None:
        raise SystemExit("tests: cannot load health_service.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


HS = load_module()


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


OPENER = urllib.request.build_opener(_NoRedirect)


def sha(token: str) -> str:
    return hashlib.sha256(token.encode("utf-8")).hexdigest()


class ServiceHarness:
    def __init__(self, auth_mode: str, creds: dict | None = None, tmp: str = "",
                 max_lines: int = 2000, keep_lines: int = 1000,
                 max_workers: int = 8, read_timeout: float = 5.0):
        self.tmp = tmp or tempfile.mkdtemp()
        self.cred_path = None
        if creds is not None:
            self.cred_path = os.path.join(self.tmp, "credentials")
            self.write_credentials(creds)
        self.store = HS.Store(os.path.join(self.tmp, "data"), max_lines, keep_lines)
        self.credentials = HS.Credentials(self.cred_path)
        self.httpd = HS.make_server(
            0, auth_mode, self.credentials, self.store, max_workers, read_timeout
        )
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()

    def write_credentials(self, creds: dict) -> None:
        """SYNTHETIC digests only -- no real credential is ever produced here."""
        if self.cred_path is None:
            raise RuntimeError("harness has no credential file")
        with open(self.cred_path, "w", encoding="utf-8") as fh:
            for dev, tok in creds.items():
                fh.write(f"{dev} {sha(tok)}\n")
        os.chmod(self.cred_path, 0o600)

    def reload_credentials(self) -> bool:
        # The same call the SIGHUP handler makes (`systemctl reload moto-health`).
        return self.credentials.reload()

    def raw(self, payload: bytes) -> bytes:
        """Raw wire bytes: urllib cannot send DUPLICATE headers."""
        sock = socket.create_connection(("127.0.0.1", self.port), timeout=10)
        try:
            sock.sendall(payload)
            chunks = []
            while True:
                data = sock.recv(4096)
                if not data:
                    break
                chunks.append(data)
            return b"".join(chunks)
        finally:
            sock.close()

    def url(self, path: str) -> str:
        return f"http://127.0.0.1:{self.port}{path}"

    def get(self, path: str, token: str | None = None):
        req = urllib.request.Request(self.url(path), method="GET")
        if token is not None:
            req.add_header("X-Moto-Auth", token)
        try:
            with OPENER.open(req, timeout=10) as resp:
                return resp.status, resp.read()
        except urllib.error.HTTPError as exc:
            return exc.code, exc.read()

    def lines(self, device: str = DEVICE):
        path = os.path.join(self.store.dir, f"health-{device}.jsonl")
        if not os.path.exists(path):
            return []
        with open(path, "r", encoding="utf-8") as fh:
            return [json.loads(x) for x in fh.read().splitlines() if x.strip()]

    def state(self, device: str = DEVICE):
        path = os.path.join(self.store.dir, f"state-{device}.json")
        with open(path, "r", encoding="utf-8") as fh:
            return json.load(fh)


VALID_Q = (
    "/health?v=1&id=tuareg660-01&fw=Oct%2016%202026&boot=31&up=5000"
    "&utc=1792316370&utc_proj=1&health=OK&err=NONE&qc=GOOD&fix=3&sats=36"
    "&hdop=1.6&pdop=2.6&q=1&att=7&sent=2&fail=5&http=715&net=Yes&tls=Yes"
    "&batt=unknown&lp=1792316370&lp_http=200"
)


class ClosedModeTests(unittest.TestCase):
    """AUTH MODE DEFAULT: nothing is accepted, no hidden open path."""

    def setUp(self):
        self.h = ServiceHarness("closed")
        self.addCleanup(self.h.close)

    def test_every_request_is_refused_even_with_a_credential(self):
        code, body = self.h.get(VALID_Q, TOKEN)
        self.assertEqual(403, code)
        self.assertIn(b"auth-not-configured", body)
        self.assertEqual([], self.h.lines())

    def test_no_state_file_is_written(self):
        self.h.get(VALID_Q, TOKEN)
        self.assertEqual(
            [], [n for n in os.listdir(self.h.store.dir) if n.startswith("state-")]
        )


class CredentialModeTests(unittest.TestCase):
    def setUp(self):
        self.h = ServiceHarness(
            "credential-file", {DEVICE: TOKEN, "other-device-01": OTHER_TOKEN}
        )
        self.addCleanup(self.h.close)

    # --- acceptance + the two clocks ------------------------------------
    def test_valid_report_is_accepted_and_keeps_the_clocks_apart(self):
        before = int(time.time())
        code, _ = self.h.get(VALID_Q, TOKEN)
        after = int(time.time())
        self.assertEqual(200, code)

        rec = self.h.lines()[0]
        # server receive time = the SERVER clock, within the request window
        self.assertTrue(before - 1 <= rec["server_received_epoch"] <= after + 1)
        self.assertTrue(rec["server_received_utc"].endswith("Z"))

        # device clock is a CLAIM, labelled, and never used as contact time
        self.assertEqual("1792316370", rec["device_utc"]["value"])
        self.assertEqual("device_reported", rec["device_utc"]["source"])
        self.assertNotEqual(rec["server_received_epoch"],
                            int(rec["device_utc"]["value"]))

        # device-reported last position time is SEPARATE and labelled
        lp = rec["device_last_position_utc"]
        self.assertEqual("1792316370", lp["value"])
        self.assertEqual("200", lp["http"])
        self.assertEqual("device_reported", lp["source"])

        # no position fields anywhere in the stored record
        blob = json.dumps(rec)
        for bad in ("lat=", "lon=", '"lat"', '"lon"', "latitude", "longitude"):
            self.assertNotIn(bad, blob)

    def test_state_separates_contact_from_position(self):
        self.h.get(VALID_Q, TOKEN)
        st = self.h.state()
        self.assertEqual("server_received", st["last_contact_source"])
        self.assertEqual("device_reported", st["last_position_source"])
        self.assertIn("last_contact_utc", st)
        self.assertIn("last_position_utc", st)

    def test_absent_position_time_is_labelled_absent(self):
        q = "/health?v=1&id=tuareg660-01&utc=1792316370"
        self.assertEqual(200, self.h.get(q, TOKEN)[0])
        rec = self.h.lines()[0]
        self.assertIsNone(rec["device_last_position_utc"]["value"])
        self.assertEqual("absent", rec["device_last_position_utc"]["source"])
        self.assertEqual("absent", self.h.state()["last_position_source"])

    def test_missing_device_clock_is_labelled_absent_and_not_invented(self):
        q = "/health?v=1&id=tuareg660-01&lp=1792316370&lp_http=200"
        self.assertEqual(200, self.h.get(q, TOKEN)[0])
        rec = self.h.lines()[0]
        self.assertIsNone(rec["device_utc"]["value"])
        self.assertEqual("absent", rec["device_utc"]["source"])
        self.assertFalse(rec["device_utc"]["projected"])
        # the SERVER contact time stays authoritative and is always present
        self.assertIsInstance(rec["server_received_epoch"], int)
        self.assertEqual("device_reported", rec["device_last_position_utc"]["source"])

    # --- authentication -------------------------------------------------
    def test_missing_credential_is_refused(self):
        self.assertEqual(403, self.h.get(VALID_Q)[0])
        self.assertEqual([], self.h.lines())

    def test_wrong_credential_is_refused(self):
        self.assertEqual(403, self.h.get(VALID_Q, OTHER_TOKEN)[0])
        self.assertEqual([], self.h.lines())

    def test_credential_is_bound_to_its_own_device_id(self):
        q = VALID_Q.replace("id=tuareg660-01", "id=other-device-01")
        self.assertEqual(403, self.h.get(q, TOKEN)[0])
        self.assertEqual([], self.h.lines())
        self.assertEqual([], self.h.lines("other-device-01"))

    def test_unknown_device_and_wrong_credential_are_indistinguishable(self):
        q_unknown = VALID_Q.replace("id=tuareg660-01", "id=unknown-device-99")
        self.assertEqual(self.h.get(q_unknown, TOKEN), self.h.get(VALID_Q, OTHER_TOKEN))
        self.assertEqual([], self.h.lines())

    def test_duplicate_auth_header_is_rejected(self):
        req = (
            "GET /health?v=1&id=tuareg660-01 HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            f"X-Moto-Auth: {TOKEN}\r\n"
            f"X-Moto-Auth: {TOKEN}\r\n"
            "\r\n"
        ).encode()
        resp = self.h.raw(req)
        self.assertTrue(resp.startswith(b"HTTP/1.1 403"), resp[:32])
        self.assertIn(b"auth-duplicate", resp)
        self.assertEqual([], self.h.lines())

    def test_duplicate_auth_header_with_two_values_is_rejected(self):
        req = (
            "GET /health?v=1&id=tuareg660-01 HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            f"X-Moto-Auth: {TOKEN}\r\n"
            f"X-Moto-Auth: {OTHER_TOKEN}\r\n"
            "\r\n"
        ).encode()
        resp = self.h.raw(req)
        self.assertTrue(resp.startswith(b"HTTP/1.1 403"), resp[:32])
        self.assertIn(b"auth-duplicate", resp)
        self.assertEqual([], self.h.lines())

    def test_oversized_auth_header_is_rejected(self):
        code, body = self.h.get(VALID_Q, "A" * (HS.MAX_AUTH_BYTES + 1))
        self.assertEqual(403, code)
        self.assertIn(b"auth-too-long", body)
        self.assertEqual([], self.h.lines())

    # --- revocation / renewal (explicit, no restart) ---------------------
    def test_credential_renewal_and_revocation_without_restart(self):
        self.assertEqual(200, self.h.get(VALID_Q, TOKEN)[0])
        # RENEW: swap the digest for another synthetic one and reload.
        self.h.write_credentials({DEVICE: OTHER_TOKEN})
        self.assertTrue(self.h.reload_credentials())
        self.assertEqual(403, self.h.get(VALID_Q, TOKEN)[0])
        self.assertEqual(200, self.h.get(VALID_Q, OTHER_TOKEN)[0])
        # REVOKE: empty file + reload -> nothing is accepted any more.
        self.h.write_credentials({})
        self.assertTrue(self.h.reload_credentials())
        self.assertEqual(403, self.h.get(VALID_Q, OTHER_TOKEN)[0])

    def test_failed_reload_keeps_the_previous_credentials(self):
        self.h.write_credentials({DEVICE: OTHER_TOKEN})
        self.assertTrue(self.h.reload_credentials())
        cred_path = self.h.cred_path
        assert cred_path is not None
        os.remove(cred_path)
        self.assertFalse(self.h.reload_credentials())
        # fail SAFE: the last good map stays in force, it does NOT open up.
        self.assertEqual(200, self.h.get(VALID_Q, OTHER_TOKEN)[0])
        self.assertEqual(403, self.h.get(VALID_Q, TOKEN)[0])

    def test_auth_key_in_the_query_is_rejected(self):
        for key in ("token", "auth", "key"):
            q = VALID_Q + f"&{key}=abc"
            code, body = self.h.get(q, TOKEN)
            self.assertEqual(400, code, key)
            self.assertIn(b"auth-in-query", body)
        self.assertEqual([], self.h.lines())

    def test_credential_is_never_written_to_the_log_or_state(self):
        self.h.get(VALID_Q, TOKEN)
        blob = json.dumps(self.h.lines()) + json.dumps(self.h.state())
        self.assertNotIn(TOKEN, blob)
        self.assertNotIn(sha(TOKEN), blob)

    # --- positionless contract -----------------------------------------
    def test_position_keys_are_rejected(self):
        for extra in ("&lat=41.0", "&lon=29.0", "&latitude=41", "&speed=5"):
            code, body = self.h.get(VALID_Q + extra, TOKEN)
            self.assertEqual(400, code, extra)
            self.assertIn(b"position-not-allowed", body)
        self.assertEqual([], self.h.lines())

    def test_unknown_key_is_rejected(self):
        code, body = self.h.get(VALID_Q + "&zzz=1", TOKEN)
        self.assertEqual(400, code)
        self.assertIn(b"unknown-key", body)
        self.assertEqual([], self.h.lines())

    def test_duplicate_key_is_rejected(self):
        code, _ = self.h.get(VALID_Q + "&id=tuareg660-01", TOKEN)
        self.assertEqual(400, code)
        self.assertEqual([], self.h.lines())

    def test_missing_schema_or_id_is_rejected(self):
        self.assertEqual(400, self.h.get("/health?v=1", TOKEN)[0])
        self.assertEqual(400, self.h.get("/health?id=tuareg660-01", TOKEN)[0])
        self.assertEqual(400, self.h.get("/health?v=2&id=tuareg660-01", TOKEN)[0])
        self.assertEqual([], self.h.lines())

    def test_oversized_query_is_rejected(self):
        q = "/health?v=1&id=tuareg660-01&fw=" + ("A" * 3000)
        self.assertEqual(414, self.h.get(q, TOKEN)[0])
        self.assertEqual([], self.h.lines())

    def test_oversized_value_is_rejected(self):
        q = "/health?v=1&id=tuareg660-01&nm=" + ("A" * 65)
        self.assertEqual(413, self.h.get(q, TOKEN)[0])
        self.assertEqual([], self.h.lines())

    # --- paths / methods / redirects ------------------------------------
    def test_exact_path_only(self):
        self.assertEqual(404, self.h.get("/healthz?v=1&id=tuareg660-01", TOKEN)[0])
        self.assertEqual(404, self.h.get("/health/x?v=1&id=tuareg660-01", TOKEN)[0])
        self.assertEqual([], self.h.lines())

    def test_non_get_is_rejected_not_redirected(self):
        for method in ("POST", "PUT", "DELETE"):
            req = urllib.request.Request(self.h.url(VALID_Q), method=method)
            req.add_header("X-Moto-Auth", TOKEN)
            try:
                with OPENER.open(req, timeout=10) as resp:
                    code = resp.status
            except urllib.error.HTTPError as exc:
                code = exc.code
            self.assertEqual(405, code, method)
        self.assertEqual([], self.h.lines())


class LogHygieneTests(unittest.TestCase):
    """The credential must never reach stderr / access / error logs."""

    def setUp(self):
        self.h = ServiceHarness("credential-file", {DEVICE: TOKEN})
        self.addCleanup(self.h.close)

    def _capture(self, fn):
        buf = io.StringIO()
        with contextlib.redirect_stderr(buf):
            fn()
        return buf.getvalue()

    def test_access_log_does_not_echo_the_query_or_the_credential(self):
        self.assertEqual("", self._capture(lambda: self.h.get(VALID_Q, TOKEN)))

    def test_auth_looking_query_is_not_echoed_on_error(self):
        out = self._capture(lambda: self.h.get(VALID_Q + f"&token={TOKEN}", TOKEN))
        self.assertNotIn(TOKEN, out)
        self.assertNotIn("token", out)

    def test_malformed_request_line_is_logged_without_request_data(self):
        out = self._capture(
            lambda: self.h.raw(b"GARBAGE " + TOKEN.encode() + b" HTTP/9.9\r\n\r\n")
        )
        self.assertNotIn(TOKEN, out)
        self.assertNotIn(sha(TOKEN), out)

    def test_handler_failure_is_logged_without_message_or_header_values(self):
        def boom():
            try:
                raise RuntimeError("leak " + TOKEN)
            except RuntimeError:
                self.h.httpd.handle_error(None, ("127.0.0.1", 0))

        out = self._capture(boom)
        self.assertIn("request-failed", out)
        self.assertNotIn(TOKEN, out)
        self.assertNotIn(sha(TOKEN), out)


class RetentionTests(unittest.TestCase):
    def test_log_keeps_only_the_window(self):
        h = ServiceHarness("credential-file", {DEVICE: TOKEN}, max_lines=5, keep_lines=2)
        self.addCleanup(h.close)
        for i in range(9):
            q = VALID_Q.replace("up=5000", f"up={5000 + i}")
            self.assertEqual(200, h.get(q, TOKEN)[0])
        self.assertLessEqual(len(h.lines()), 5)
        self.assertGreaterEqual(len(h.lines()), 1)


class PureFunctionTests(unittest.TestCase):
    def test_parse_rejects_position_and_accepts_the_device_keys(self):
        params = HS.parse_and_validate("v=1&id=tuareg660-01&q=2&lp=1792316370")
        self.assertEqual("tuareg660-01", params["id"])
        with self.assertRaises(HS.AuthError) as ctx:
            HS.parse_and_validate("v=1&id=tuareg660-01&lat=41.0")
        self.assertEqual("position-not-allowed", ctx.exception.why)

    def test_credentials_file_holds_digests_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "credentials")
            with open(path, "w", encoding="utf-8") as fh:
                fh.write(f"{DEVICE} {sha(TOKEN)}\n")
            creds = HS.Credentials(path)
            self.assertTrue(creds.check(DEVICE, TOKEN))
            self.assertFalse(creds.check(DEVICE, OTHER_TOKEN))
            self.assertFalse(creds.check("unknown-device", TOKEN))
            with open(path, "r", encoding="utf-8") as fh:
                self.assertNotIn(TOKEN, fh.read())

    def test_malformed_digest_lines_are_ignored(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "credentials")
            with open(path, "w", encoding="utf-8") as fh:
                fh.write(f"{DEVICE} not-a-digest\n")                # not hex
                fh.write(f"{DEVICE} {sha(TOKEN)[:-4]}\n")           # truncated
                fh.write(f"# {DEVICE} {sha(OTHER_TOKEN)}\n")        # comment
            creds = HS.Credentials(path)
            # fail closed: a typo can never become a working credential ...
            self.assertFalse(creds.check(DEVICE, TOKEN))
            self.assertFalse(creds.check(DEVICE, sha(TOKEN)))
            # ... and a commented-out line is not a credential either
            self.assertFalse(creds.check(DEVICE, OTHER_TOKEN))


class ReloadReportingTests(unittest.TestCase):
    """A FAILED reload must never be reported as a success to the operator."""

    def setUp(self):
        self.h = ServiceHarness("credential-file", {DEVICE: TOKEN})
        self.addCleanup(self.h.close)

    def _report(self):
        buf = io.StringIO()
        with contextlib.redirect_stderr(buf):
            ok = HS._reload_credentials_and_report(self.h.credentials)
        return ok, buf.getvalue()

    def test_successful_reload_is_reported_as_ok(self):
        self.h.write_credentials({DEVICE: OTHER_TOKEN})
        ok, out = self._report()
        self.assertTrue(ok)
        self.assertIn("credentials reload ok", out)
        self.assertNotIn("NOT APPLIED", out)
        self.assertNotIn(TOKEN, out)

    def test_failed_reload_is_reported_as_revocation_not_applied(self):
        cred_path = self.h.cred_path
        assert cred_path is not None
        os.remove(cred_path)
        ok, out = self._report()
        # `systemctl reload` still exits 0, so the LINE is the operator's only
        # signal -- it must not read like a success.
        self.assertFalse(ok)
        self.assertNotIn("reload ok", out)
        self.assertIn("CREDENTIAL RELOAD FAILED", out)
        self.assertIn("REVOCATION NOT APPLIED", out)
        self.assertIn("STILL IN FORCE", out)
        self.assertNotIn(TOKEN, out)
        self.assertNotIn(sha(TOKEN), out)
        # and the old credential really is still accepted
        self.assertEqual(200, self.h.get(VALID_Q, TOKEN)[0])


class ConcurrencyTests(unittest.TestCase):
    """The store lock must cover append + trim + state for ONE record."""

    def test_concurrent_reports_are_all_recorded_without_loss(self):
        h = ServiceHarness(
            "credential-file", {DEVICE: TOKEN},
            max_lines=1000, keep_lines=500, max_workers=6,
        )
        self.addCleanup(h.close)
        errors: list = []

        def worker(n: int) -> None:
            for i in range(6):
                q = VALID_Q.replace("up=5000", f"up={1000 + n * 10 + i}")
                code, _ = h.get(q, TOKEN)
                if code != 200:
                    errors.append((n, i, code))

        threads = [threading.Thread(target=worker, args=(n,)) for n in range(1, 7)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()

        self.assertEqual([], errors)
        self.assertEqual(36, len(h.lines()))          # not one update was lost
        # `lp_http` is a DEVICE-REPORTED string field: compared as-is.
        self.assertEqual("200", h.state()["last_position_http"])

    def test_concurrent_appends_never_exceed_the_cap(self):
        h = ServiceHarness(
            "credential-file", {DEVICE: TOKEN},
            max_lines=12, keep_lines=6, max_workers=6,
        )
        self.addCleanup(h.close)

        def burst() -> None:
            for _ in range(7):
                h.get(VALID_Q, TOKEN)

        threads = [threading.Thread(target=burst) for _ in range(6)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertTrue(1 <= len(h.lines()) <= 12)
        with open(os.path.join(h.store.dir, f"state-{DEVICE}.json"),
                  "r", encoding="utf-8") as fh:
            json.load(fh)  # the state snapshot is never left half-written


class SlowRequestTests(unittest.TestCase):
    """A stuck client must neither be recorded nor hold the single worker."""

    def test_incomplete_post_is_refused_fast_and_does_not_block(self):
        h = ServiceHarness(
            "credential-file", {DEVICE: TOKEN}, max_workers=2, read_timeout=0.8
        )
        self.addCleanup(h.close)
        sock = socket.create_connection(("127.0.0.1", h.port), timeout=5)
        try:
            sock.sendall(
                b"POST /health?v=1&id=tuareg660-01 HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\n"
                + b"X-Moto-Auth: " + TOKEN.encode() + b"\r\n"
                b"Content-Length: 500\r\n\r\n"
            )  # the body never arrives
            started = time.time()
            code, _ = h.get(VALID_Q, TOKEN)   # a NORMAL request must still work
            elapsed = time.time() - started
            self.assertEqual(200, code)
            self.assertLess(elapsed, 3.0)

            sock.settimeout(3)
            data = sock.recv(4096)
            self.assertIn(b"405", data)       # refused before any body was read
            self.assertEqual(1, len(h.lines()))  # only the normal request
        finally:
            sock.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
