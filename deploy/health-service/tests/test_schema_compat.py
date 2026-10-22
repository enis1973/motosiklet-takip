#!/usr/bin/env python3
"""SCHEMA COMPATIBILITY: the device serializer -> the receiver's whitelist.

This is NOT a "hand-invented query" test. Every expectation is derived from the
REAL serializer:

  * the key SET and key ORDER are read from `src/health_report.cpp`
    (`buildQuery()`'s `appendKey(q, "<key>", ...)` calls);
  * the length bounds and the id limit are read from `src/health_report.h`
    (`kSchemaVersion`, `kMaxQueryLen`, `kMaxIdLen`, `kMaxFirmwareLen`,
    `kMaxReasonLen`);
  * the golden queries below are the literal WIRE form the serializer emits for a
    fully-populated snapshot and for an all-invalid ("unknown"/`never`) snapshot,
    written in the serializer's own emission order and value mapping. The
    `test_golden_query_key_order_is_the_serializer_order` test binds them to the
    extracted key order, so a firmware field added/renamed without touching this
    file makes the suite FAIL -- that is the point.

Values are percent-encoded the way `urlEncode()` does it (everything outside the
RFC 3986 unreserved set `ALPHA / DIGIT / - . _ ~` is encoded), using
`urllib.parse.quote(..., safe="-._~")`.

Run:  python -m unittest discover -s deploy/health-service/tests -v
"""

from __future__ import annotations

import os
import re
import unittest
from urllib.parse import quote

from test_health_service import DEVICE, HS, TOKEN, ServiceHarness, sha

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
SRC_CPP = os.path.join(ROOT, "src", "health_report.cpp")
SRC_H = os.path.join(ROOT, "src", "health_report.h")


def _read(path: str) -> str:
    with open(path, "r", encoding="utf-8") as fh:
        return fh.read()


CPP = _read(SRC_CPP)
HDR = _read(SRC_H)

# --- what the REAL serializer emits ----------------------------------------
DEVICE_KEYS = re.findall(r'appendKey\(q,\s*"([a-z0-9_]+)"', CPP)

def _const(name: str) -> int:
    match = re.search(rf"{name}\s*=\s*(\d+)", HDR)
    if match is None:
        raise RuntimeError(f"test: cannot read {name} from src/health_report.h")
    return int(match.group(1))


SCHEMA_VERSION = _const("kSchemaVersion")
MAX_QUERY_LEN = _const("kMaxQueryLen")
MAX_ID_LEN = _const("kMaxIdLen")
MAX_FIRMWARE_LEN = _const("kMaxFirmwareLen")
MAX_REASON_LEN = _const("kMaxReasonLen")

# The two DEVICE-REPORTED time keys the receiver adds; `buildQuery()` does NOT
# emit them (it has no absolute last-position time -- only `send_age_s`).
SERVER_TIME_KEYS = {"lp", "lp_http"}


def enc(value: str) -> str:
    """Exactly `healthreport::urlEncode()`'s unreserved set, nothing else safe."""
    return quote(value, safe="-._~")


FW = "Oct 16 2026 19:39:16"

# Fully-populated snapshot (the "happy" wire form).
FULL = (
    f"v={SCHEMA_VERSION}&id={DEVICE}&fw={enc(FW)}&boot=31&up=5000"
    "&utc=1792316370&utc_proj=1&health=OK&hreason=unknown&err=none&qc=good"
    "&fix=3&sats=36&hdop=1.60&pdop=2.60&fix_age_s=0&send_age_s=5"
    "&net_age_s=never&tls_age_s=never&q=1&qp=2&qs=3&qd=4&att=2&sent=2&fail=5"
    "&http=200&net=1&nm=apn_ok&tls=1&hr=ok&hr_att=7&hr_sent=5&hr_fail=2"
    "&hr_last=503&batt=max17048&bpct=57&bmv=3987"
)

# A freshly booted / unmeasured device: EVERY value is the explicit unknown/never
# token, `utc=unknown&utc_proj=0`, counters are real zeros.
FRESH = (
    f"v={SCHEMA_VERSION}&id={DEVICE}&fw={enc(FW)}&boot=unknown&up=unknown"
    "&utc=unknown&utc_proj=0&health=unknown&hreason=unknown&err=unknown"
    "&qc=unknown&fix=unknown&sats=unknown&hdop=unknown&pdop=unknown"
    "&fix_age_s=never&send_age_s=never&net_age_s=never&tls_age_s=never"
    "&q=0&qp=0&qs=0&qd=0&att=0&sent=0&fail=0&http=unknown&net=unknown"
    "&nm=unknown&tls=unknown&hr=unknown&hr_att=0&hr_sent=0&hr_fail=0"
    "&hr_last=unknown&batt=unknown&bpct=unknown&bmv=unknown"
)


def keys_of(query: str) -> list[str]:
    return [pair.split("=", 1)[0] for pair in query.split("&")]


class SerializerSourceTests(unittest.TestCase):
    """The receiver's contract vs. the serializer's SOURCE (no invented query)."""

    def test_serializer_keys_were_found(self):
        # Sanity: the extraction must not silently match nothing.
        self.assertGreater(len(DEVICE_KEYS), 30, DEVICE_KEYS)
        self.assertIn("id", DEVICE_KEYS)
        self.assertIn("fw", DEVICE_KEYS)
        self.assertIn("batt", DEVICE_KEYS)
        self.assertEqual(len(DEVICE_KEYS), len(set(DEVICE_KEYS)))  # no duplicates

    def test_every_serialized_key_is_accepted_by_the_receiver(self):
        missing = set(DEVICE_KEYS) - HS.ALLOWED_KEYS
        self.assertEqual(set(), missing, f"receiver would reject: {sorted(missing)}")

    def test_whitelist_is_not_wider_than_serializer_plus_time_keys(self):
        extra = set(HS.ALLOWED_KEYS) - set(DEVICE_KEYS) - {"v"}
        self.assertEqual(SERVER_TIME_KEYS, extra)

    def test_golden_query_key_order_is_the_serializer_order(self):
        expected = ["v"] + DEVICE_KEYS
        self.assertEqual(expected, keys_of(FULL))
        self.assertEqual(expected, keys_of(FRESH))

    def test_receiver_limits_do_not_contradict_the_serializer(self):
        self.assertGreaterEqual(HS.MAX_QUERY_BYTES, MAX_QUERY_LEN)
        self.assertGreaterEqual(HS.MAX_VALUE_BYTES, MAX_FIRMWARE_LEN)
        self.assertGreaterEqual(HS.MAX_VALUE_BYTES, MAX_REASON_LEN)

    def test_value_and_id_grammar_match_what_the_serializer_can_emit(self):
        for ok in (FW, "unknown", "never", "(HTTP 500)", "a&b=c", "it's", "x/y-z_1.0~"):
            self.assertTrue(HS.VALUE_RE.match(ok), ok)
        for bad in ("a\nb", "a\rb", 'a"b', "a\\b", "a\tb", "\x00"):
            self.assertFalse(HS.VALUE_RE.match(bad), bad)
        self.assertTrue(HS.ID_RE.match("a" * MAX_ID_LEN))
        self.assertFalse(HS.ID_RE.match("a" * (MAX_ID_LEN + 1)))
        self.assertTrue(HS.ID_RE.match("tuareg660-01"))
        self.assertFalse(HS.ID_RE.match("transponder/x"))  # never a path separator


class DeviceSchemaAcceptedTests(unittest.TestCase):
    """The real serializer output must be ACCEPTED and stored losslessly."""

    def setUp(self):
        self.h = ServiceHarness("credential-file", {DEVICE: TOKEN})
        self.addCleanup(self.h.close)

    def _get(self, query: str, token: str = TOKEN):
        return self.h.get("/health?" + query, token)

    def test_full_serializer_query_is_accepted(self):
        code, body = self._get(FULL)
        self.assertEqual(200, code, body)
        rec = self.h.lines()[0]
        # every serialized field survives into the record (v/id/utc are promoted)
        self.assertEqual(set(DEVICE_KEYS) - {"id", "utc"}, set(rec["metrics"]))
        self.assertEqual(SCHEMA_VERSION, rec["schema"])
        self.assertEqual(DEVICE, rec["device_id"])
        self.assertEqual(FW, rec["metrics"]["fw"])          # spaces/colons decoded
        self.assertEqual("max17048", rec["metrics"]["batt"])
        self.assertEqual("57", rec["metrics"]["bpct"])
        self.assertEqual("3987", rec["metrics"]["bmv"])
        self.assertEqual("1792316370", rec["device_utc"]["value"])
        self.assertTrue(rec["device_utc"]["projected"])

    def test_fresh_unknown_never_query_is_accepted(self):
        code, body = self._get(FRESH)
        self.assertEqual(200, code, body)
        rec = self.h.lines()[0]
        self.assertEqual(set(DEVICE_KEYS) - {"id", "utc"}, set(rec["metrics"]))
        for key in ("boot", "up", "health", "hreason", "err", "qc", "fix", "sats",
                    "hdop", "pdop", "http", "net", "nm", "tls", "hr", "hr_last",
                    "batt", "bpct", "bmv"):
            self.assertEqual("unknown", rec["metrics"][key], key)
        for key in ("fix_age_s", "send_age_s", "net_age_s", "tls_age_s"):
            self.assertEqual("never", rec["metrics"][key], key)
        # `utc=unknown` is NOT invented into a time by the server
        self.assertIsNone(rec["device_utc"]["value"])
        self.assertEqual("absent", rec["device_utc"]["source"])
        self.assertFalse(rec["device_utc"]["projected"])

    def test_firmware_stamp_at_the_serializer_limit_is_accepted(self):
        fw = ("build 2026 10 22 19 39 16 " * 3)[:MAX_FIRMWARE_LEN - 1] + "Z"
        self.assertEqual(MAX_FIRMWARE_LEN, len(fw))
        q = FULL.replace(f"fw={enc(FW)}", f"fw={enc(fw)}")
        code, body = self._get(q)
        self.assertEqual(200, code, body)
        self.assertEqual(fw, self.h.lines()[0]["metrics"]["fw"])

    def test_firmware_stamp_over_the_server_limit_is_refused(self):
        fw = "f" * (MAX_FIRMWARE_LEN + 1)  # buildQuery() would refuse this too
        q = FULL.replace(f"fw={enc(FW)}", f"fw={fw}")
        code, body = self._get(q)
        self.assertEqual(413, code, body)
        self.assertIn(b"value-too-long", body)
        self.assertEqual([], self.h.lines())

    def test_reason_at_the_limit_with_punctuation_is_accepted(self):
        reason = ("(HTTP 500) & retry/1 " * 4)[:MAX_REASON_LEN]
        self.assertEqual(MAX_REASON_LEN, len(reason))
        q = FULL.replace("hreason=unknown", f"hreason={enc(reason)}")
        code, body = self._get(q)
        self.assertEqual(200, code, body)
        self.assertEqual(reason, self.h.lines()[0]["metrics"]["hreason"])

    def test_max_length_device_id_is_accepted(self):
        long_id = "a" * MAX_ID_LEN
        h = ServiceHarness("credential-file", {long_id: TOKEN})
        self.addCleanup(h.close)
        q = FULL.replace(f"id={DEVICE}", f"id={long_id}")
        code, body = h.get("/health?" + q, TOKEN)
        self.assertEqual(200, code, body)
        self.assertEqual(long_id, h.lines(long_id)[0]["device_id"])

    def test_positionless_and_no_auth_in_query_are_still_enforced(self):
        for extra, why in (("&lat=41.0", b"position-not-allowed"),
                           ("&lon=29.0", b"position-not-allowed"),
                           ("&speed=5", b"position-not-allowed"),
                           ("&token=abc", b"auth-in-query")):
            code, body = self._get(FULL + extra)
            self.assertEqual(400, code, extra)
            self.assertIn(why, body, extra)
        self.assertEqual([], self.h.lines())

    def test_stored_record_holds_no_coordinate(self):
        self.assertEqual(200, self._get(FULL)[0])
        blob = repr(self.h.lines()[0]).lower()
        keys = set(self.h.lines()[0]["metrics"])
        for bad in ("lat", "lon", "lng", "latitude", "longitude", "altitude",
                    "speed", "bearing", "position"):
            self.assertNotIn(bad, keys, bad)
            self.assertNotIn(f"'{bad}'", blob, bad)
        # the credential never reaches the record either
        self.assertNotIn(TOKEN, blob)
        self.assertNotIn(sha(TOKEN), blob)


if __name__ == "__main__":
    unittest.main(verbosity=2)
