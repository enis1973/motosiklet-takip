// ---------------------------------------------------------------------------
// Hardware-free tests for the continuous tracker
// (src/track_policy.* and src/tracker.*).
//
// Run with:  pio test -e native
//
// The pure policy functions are exercised directly, and tracker::step() is
// driven with the SAME scripted in-memory stream + simulated clock used by the
// HTTPS-test suite. The tests encode the review requirements:
//   * boot needs NO laptop (no "TIME_REQUEST"); UTC comes from the module GNSS;
//   * new / old / invalid fixes are classified correctly;
//   * at most ONE position per 60 s;
//   * time keeps progressing (and millis() wraparound is handled);
//   * network failure backoff grows and is capped; a desync stops everything;
//   * after a fix loss the tracker re-acquires instead of giving up.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "at_client.h"
#include "at_stream.h"
#include "isrg_root_x1_pem.h"
#include "net_recovery.h"
#include "run_state.h"
#include "track_policy.h"
#include "tracker.h"
#include "tls_context.h"

// The project's Unity build is compiled WITHOUT double support (no
// UNITY_INCLUDE_DOUBLE), so provide a tolerance-based comparison for the
// anchor assertions below instead of relying on TEST_ASSERT_EQUAL_DOUBLE.
static void assertDoubleNear(double expected, double actual) {
  TEST_ASSERT_TRUE(std::fabs(expected - actual) < 1e-6);
}
#undef TEST_ASSERT_EQUAL_DOUBLE
#define TEST_ASSERT_EQUAL_DOUBLE(expected, actual) \
  assertDoubleNear((expected), (actual))

namespace {

// --- Simulated time --------------------------------------------------------
uint32_t g_now = 0;
uint32_t mockNow() { return g_now; }
void mockDelay(uint32_t ms) { g_now += ms; }

// --- Scripted stream (identical shape to test_https_test) ------------------
class ScriptedStream : public at::ByteStream {
 public:
  struct Rule {
    std::string token;
    std::string response;
    uint32_t afterMs;
    std::string afterText;
    bool exact;
    bool once;
  };

  void begin() override {}

  void addRule(const std::string& token, const std::string& response,
               uint32_t afterMs = 0, const std::string& afterText = std::string(),
               bool exact = false, bool once = false) {
    Rule r;
    r.token = token;
    r.response = response;
    r.afterMs = afterMs;
    r.afterText = afterText;
    r.exact = exact;
    r.once = once;
    _rules.push_back(r);
  }

  int available() override {
    fire();
    return static_cast<int>(_rx.size() - _pos);
  }

  int read() override {
    g_now += 1;
    fire();
    if (_pos >= _rx.size()) {
      return -1;
    }
    return static_cast<unsigned char>(_rx[_pos++]);
  }

  void write(const char* data, size_t len) override {
    _tx.append(data, len);
    const std::string chunk(data, len);
    if (_rx.size() != _pos) {
      return;  // an unread answer is still pending: do not stack another
    }
    _rx.clear();
    _pos = 0;
    for (size_t i = 0; i < _rules.size(); ++i) {
      const Rule r = _rules[i];
      const bool match = r.exact ? (chunk == r.token)
                                 : (chunk.size() >= r.token.size() &&
                                    chunk.compare(0, r.token.size(), r.token) == 0);
      if (match) {
        _rx += r.response;
        if (r.afterMs > 0) {
          _sched.push_back({g_now + r.afterMs, r.afterText, false});
        }
        if (r.once) {
          _rules.erase(_rules.begin() + static_cast<long>(i));
        }
        break;
      }
    }
  }

  const std::string& tx() const { return _tx; }

 private:
  struct Scheduled {
    uint32_t atMs;
    std::string text;
    bool fired;
  };

  void fire() {
    for (size_t i = 0; i < _sched.size(); ++i) {
      if (!_sched[i].fired && g_now >= _sched[i].atMs) {
        if (_rx.size() == _pos) {
          _rx.clear();
          _pos = 0;
        }
        _rx += _sched[i].text;
        _sched[i].fired = true;
      }
    }
  }

  std::string _rx;
  size_t _pos = 0;
  std::string _tx;
  std::vector<Rule> _rules;
  std::vector<Scheduled> _sched;
};

at::Limits testLimits() {
  at::Limits limits;
  limits.maxLineBytes = 160;
  limits.maxResponseBytes = 640;
  limits.silenceMs = 20;
  limits.silenceMaxWaitMs = 200;
  limits.retryCap = 8;
  return limits;
}

size_t countOccurrences(const std::string& haystack, const std::string& needle) {
  size_t count = 0;
  size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

// A +CGPSINFO answer carrying a valid fix and a valid UTC (010124 = 2024-01-01).
const char* kCgpsFixed2024() {
  return "+CGPSINFO: 4100.0000,N,02900.0000,E,010124,000000.0,10.0,0.0,0.0\r\nOK\r\n";
}

// A QUALITY +CGNSSINFO (official STANDARD layout): mode=3, GPS=12, GLO=4,
// BDO=2 -> 18 visible sats, PDOP=1.5 (<=4.0), HDOP=0.9 (<=2.5) -> passes the
// quality gate. Coordinates are SYNTHETIC.
const char* kCgnssQuality2024() {
  return "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,0.0,1.5,0.9,1.2\r\nOK\r\n";
}

constexpr uint32_t kFixEpoch = 1704067200u;  // 2024-01-01T00:00:00Z

// --- tracker Config used by the integration tests --------------------------
tracker::Config testCfg() {
  tracker::Config cfg;
  cfg.rootUrl = "https://example.test/";
  cfg.ingestUrl = "https://example.test/ingest";
  cfg.uniqueId = "tuareg660-01";
  cfg.sslCfgId = 2;
  cfg.caFileName = "isrgrootx1.pem";
  cfg.caPem = tlsctx::kIsrgRootX1Pem;
  cfg.caPemLen = tlsctx::kIsrgRootX1PemLen;
  cfg.cadence.sendIntervalSec = 60;
  cfg.cadence.maxFixAgeSec = 900;
  cfg.cadence.futureTolSec = 30;
  cfg.gnssMaxWaitMs = 4000;
  cfg.gnssPollIntervalMs = 100;
  cfg.gnssReadyWaitMs = 50;
  cfg.gnssProbeTimeoutMs = 100;
  cfg.gnssAllowRecovery = false;
  // SCHEDULER-LEVEL GNSS SLICING: the slice is clipped to gnssMaxWaitMs, so these
  // defaults preserve the ORIGINAL one-attempt-per-step behaviour of the existing
  // tests; the slicing tests below set explicit values.
  cfg.gnssSliceMs = 4000;      // == gnssMaxWaitMs: ONE slice per attempt
  cfg.gnssSlicePauseMs = 100;
  // The bounded NETWORK round is exercised by its own tests (and by the tracker
  // tests that opt in): the pre-existing fixtures script only the commands the
  // SEND path used before, so it stays OFF here and each test enables it
  // explicitly. The device enables it in main.cpp.
  cfg.netRecoveryEnabled = false;
  cfg.netPlan.commandTimeoutMs = 100;
  cfg.netPlan.retries = 0;
  cfg.netPlan.pauseMs = 10;
  cfg.netPlan.maxRoundMs = 100000u;
  cfg.desyncRecoveryRounds = 2;
  cfg.desyncRecoveryBackoffMs = 100u;
  cfg.maxQueuedAgeSec = 0;  // queue hygiene is covered by its own test
  cfg.fixRetryIntervalMs = 100;
  cfg.backoffBaseMs = 100;
  cfg.backoffCapMs = 1000;
  cfg.maxSleepMs = 1000;
  cfg.rootCheckAtStartup = true;
  cfg.commandTimeoutMs = 100;
  cfg.powerTimeoutMs = 100;
  cfg.urcTimeoutMs = 200;
  cfg.promptTimeoutMs = 100;
  cfg.certDownTimeoutMs = 200;
  cfg.handshakeTimeoutMs = 100;
  cfg.handshakeTries = 2;
  cfg.retries = 0;
  return cfg;
}

// A full successful rule set: GNSS fix + TLS ctx 2 (ISRG Root X1) + HTTP 200.
void addSuccessRules(ScriptedStream& s) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,42\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"25/01/01,00:00:00+00\"\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s.addRule("AT+CGNSSINFO", kCgnssQuality2024());
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

// GNSS engine ON but no fix at all (well-formed empty +CGPSINFO).
void addNoFixRules(ScriptedStream& s) {
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

// Only the handshake works; AT+CGNSSPWR? times out and latches a desync.
void addDesyncRules(ScriptedStream& s) {
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

// GNSS readiness via the READY URC (the engine was OFF, so NO +CGPSINFO probe is
// sent). The FIRST poll then times out ONCE (a transient); the bounded resync
// re-proves the link and the next poll returns a valid fix. TLS ctx 2 + root +
// ingest then succeed -- the whole proven send path is exercised.
void addResyncSuccessRules(ScriptedStream& s) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,42\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"25/01/01,00:00:00+00\"\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR=1", "+CGNSSPWR: READY!\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 0\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "", 0, std::string(), false, /*once=*/true);  // poll timeout
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s.addRule("AT+CGNSSINFO", kCgnssQuality2024());  // quality gate query
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

// GNSS initially ON with NO READY URC and BOTH probes REJECTED -> the ONE
// controlled power-cycle (OFF verified, then ON again -> READY) -> a fix -> send.
// This mirrors the successful tracktest, now applied to the tracker startup.
void addRecoverySuccessRules(ScriptedStream& s) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,42\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"25/01/01,00:00:00+00\"\r\nOK\r\n");
  // Readiness: initially ON, NO READY URC, BOTH probes rejected (one-shot).
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n", 0, std::string(), false, true);
  s.addRule("AT+CGPSINFO", "+CME ERROR: 3\r\n", 0, std::string(), false, true);
  s.addRule("AT+CGNSSINFO", "+CME ERROR: 3\r\n", 0, std::string(), false, true);
  // The ONE recovery: OFF -> confirmed OFF -> ON again -> READY.
  s.addRule("AT+CGNSSPWR=0", "OK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 0\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR=1", "+CGNSSPWR: READY!\r\nOK\r\n");
  // After recovery the poll returns a valid fix, then the quality gate query is
  // answered (the earlier one-shot rejection rule was already consumed).
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s.addRule("AT+CGNSSINFO", kCgnssQuality2024());  // quality gate query
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

// --- Stationary-filter test helpers ----------------------------------------
trackpolicy::MovementFix mvFix(double lat, double lon, bool speedValid,
                               double speedKmh, uint32_t epoch = 0) {
  trackpolicy::MovementFix f;
  f.lat = lat;
  f.lon = lon;
  f.speedValid = speedValid;
  f.speedKmh = speedKmh;
  f.epoch = epoch;
  return f;
}

// A fix offset from a base point by (east, north) metres (small offsets only).
trackpolicy::MovementFix mvOffset(double baseLat, double baseLon, double eastM,
                                  double northM, bool speedValid = false,
                                  double speedKmh = 0.0, uint32_t epoch = 0) {
  static const double kDegToRad = 3.14159265358979323846 / 180.0;
  const double latPerM = 1.0 / 111320.0;
  const double lonPerM = 1.0 / (111320.0 * std::cos(baseLat * kDegToRad));
  return mvFix(baseLat + northM * latPerM, baseLon + eastM * lonPerM, speedValid,
               speedKmh, epoch);
}

// Seed a pre-established anchor at the success fix (41.0, 29.0) so the tests that
// are NOT about anchor building can exercise a single cycle. The anchor-builder
// path has its own tests.
void seedAnchor(tracker::Status& st) {
  // The estimator is NOT exercised here: seed an already-established anchor so
  // the movement/send tests can drive ONE cycle. The estimation itself is
  // covered by the estimator tests and the tracker anchor tests below.
  st.anchor.hasAnchor = true;
  st.anchor.anchorLat = 41.0;
  st.anchor.anchorLon = 29.0;
  st.anchor.count = 5;
  st.movement.hasAnchor = true;
  st.movement.anchorLat = 41.0;
  st.movement.anchorLon = 29.0;
}

// TLS ctx 2 + CA + clock rules (needed only for the FIRST cycle of a boot).
void addTlsProvisionRules(ScriptedStream& s) {
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"25/01/01,00:00:00+00\"\r\nOK\r\n");
}

// ONE cycle whose MATCHED answer reports a ~15 m north DRIFT of the anchor at a
// NEW GNSS time (00:01:00) with a NOISY GNSS speed of 2.0 knots (= 3.7 km/h >= 3)
// and a good HDOP. The drift is INSIDE the 35 m anchor radius, so it MUST stay
// STATIONARY-ANCHORED: the ANCHOR is reported with the new timestamp and the
// drifting coordinate is never sent (the noisy speed alone never moves a fix).
void addDriftCycleRules(ScriptedStream& s) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,42\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  addTlsProvisionRules(s);
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  // 000100 = 00:01:00 (+60 s). In ddmm.mmmm, 4100.0081 N is 41 deg 00.0081 min =
  // 41.000135 deg = ~15.0 m north of the synthetic base point (4100.0000 N).
  s.addRule("AT+CGPSINFO",
            "+CGPSINFO: 4200.0000,N,03000.0000,E,010124,000100.0,50.0,2.0,0.0\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,12,4,2,4100.0081,N,02900.0000,E,010124,000100.0,50.0,"
            "0.0,0.0,1.5,1.0,1.2\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

// --- Distinct-GNSS-time fixtures for the ANCHOR path ------------------------
// The anchor estimator requires DISTINCT GNSS times, so these helpers build a
// +CGPSINFO / +CGNSSINFO pair whose UTC can be varied per poll. EVERY coordinate
// below is SYNTHETIC (the one synthetic point the other fixtures already use);
// no real reference position is embedded in this project.
constexpr double kBaseLat = 41.0;
constexpr double kBaseLon = 29.0;
constexpr double kDegToRad = 3.14159265358979323846 / 180.0;

struct ScriptedSample {
  double eastM = 0.0;
  double northM = 0.0;
  double hdop = 1.0;
};

// Seconds-of-day -> the documented hhmmss form. A naive "%06d" is WRONG past 59 s
// (60 s would become "000060" = 00:00:60, an impossible time the fixture must
// never produce).
std::string hhmmss(int secondOfDay) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "%02d%02d%02d", (secondOfDay / 3600) % 24,
                (secondOfDay / 60) % 60, secondOfDay % 60);
  return std::string(buf);
}

// A +CGPSINFO answer with a VALID but deliberately WRONG position (42 N / 30 E)
// and the given UTC second (010124 = 2024-01-01). It acts ONLY as the
// fix-presence probe: the anchor must come from the MATCHED +CGNSSINFO position,
// never from this one -- which is exactly what the assertions below prove.
std::string cgpsProbeAt(int secondOfDay, double speedKn = 0.0) {
  const std::string utcField = hhmmss(secondOfDay);
  char buf[160];
  // NOTE: the optional METRIC fields (alt/speed/course) of THIS answer are the
  // ones the tracker pairs with the matched +CGNSSINFO position (the +CGNSSINFO
  // speed field is not parsed), so a MOVING-route fixture must set the speed HERE.
  std::snprintf(
      buf, sizeof(buf),
      "+CGPSINFO: 4200.0000,N,03000.0000,E,010124,%s.0,50.0,%.2f,0.0\r\nOK\r\n",
      utcField.c_str(), speedKn);
  return std::string(buf);
}

// A MATCHED quality +CGNSSINFO (official STANDARD layout, q = 4): position =
// the synthetic base point offset by (eastM, northM) metres, UTC = secondOfDay,
// HDOP = hdop. `decimalForm` uses the decimal-degree coordinate form instead of
// ddmm.mmmm, so BOTH documented forms stay covered.
std::string cgnssMatchedAt(int secondOfDay, double eastM, double northM,
                           double hdop, bool decimalForm = false,
                           double speedKn = 0.0) {
  const double latDeg = kBaseLat + northM / 111320.0;
  const double lonDeg =
      kBaseLon + eastM / (111320.0 * std::cos(kBaseLat * kDegToRad));
  char latField[24];
  char lonField[24];
  if (decimalForm) {
    std::snprintf(latField, sizeof(latField), "%.6f", latDeg);
    std::snprintf(lonField, sizeof(lonField), "%.6f", lonDeg);
  } else {
    // ddmm.mmmm means degrees*100 + MINUTES. Encoding `deg * 100` (treating the
    // fractional degree as fractional minutes) is WRONG: it inflates every offset
    // by a factor of 60.
    const double latWhole = std::floor(latDeg);
    const double lonWhole = std::floor(lonDeg);
    std::snprintf(latField, sizeof(latField), "%09.4f",
                  latWhole * 100.0 + (latDeg - latWhole) * 60.0);
    std::snprintf(lonField, sizeof(lonField), "%010.4f",
                  lonWhole * 100.0 + (lonDeg - lonWhole) * 60.0);
  }
  const std::string utcField = hhmmss(secondOfDay);
  char buf[224];
  // Field 12 is <speed> in KNOTS (documented): a moving route needs a valid,
  // non-zero GNSS speed, so it is settable here (default 0 = parked noise).
  std::snprintf(buf, sizeof(buf),
                "+CGNSSINFO: 3,12,4,2,%s,N,%s,E,010124,%s.0,50.0,%.2f,0.0,1.5,"
                "%.2f,1.2\r\nOK\r\n",
                latField, lonField, utcField.c_str(), speedKn, hdop);
  return std::string(buf);
}

// One cycle of rules that yields `n` MATCHED samples, each with its OWN GNSS time
// (startSecond + i), plus the TLS/web-root/send path. Polls past the scripted
// samples repeat one already-used time, so the acquisition cannot invent a new
// sample and must end on its own bounded budget.
void addAnchorCycleRules(ScriptedStream& s, const ScriptedSample* samples, int n,
                         int startSecond, bool decimalForm = false,
                         const char* cgnssOverride = nullptr,
                         int sparePolls = 3) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,42\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  addTlsProvisionRules(s);
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  for (int i = 0; i < n; ++i) {
    s.addRule("AT+CGPSINFO", cgpsProbeAt(startSecond + i), 0, std::string(),
              false, /*once=*/true);
    s.addRule("AT+CGNSSINFO",
              cgnssOverride != nullptr
                  ? std::string(cgnssOverride)
                  : cgnssMatchedAt(startSecond + i, samples[i].eastM,
                                   samples[i].northM, samples[i].hdop,
                                   decimalForm),
              0, std::string(), false, /*once=*/true);
  }
  // SPARE answers with FURTHER distinct times: the GNSS readiness probes may
  // consume answers BEFORE the poll loop starts, so the scripted samples must
  // never be the only distinct times available.
  const double sEast = (n > 0) ? samples[0].eastM : 0.0;
  const double sNorth = (n > 0) ? samples[0].northM : 0.0;
  const double sHdop = (n > 0) ? samples[0].hdop : 1.0;
  for (int i = 0; i < sparePolls; ++i) {
    const int sec = startSecond + n + i;
    s.addRule("AT+CGPSINFO", cgpsProbeAt(sec), 0, std::string(), false,
              /*once=*/true);
    s.addRule("AT+CGNSSINFO",
              cgnssOverride != nullptr
                  ? std::string(cgnssOverride)
                  : cgnssMatchedAt(sec, sEast, sNorth, sHdop, decimalForm),
              0, std::string(), false, /*once=*/true);
  }
  // Anything past the scripted answers repeats the FIRST scripted time, so an
  // extra poll can only ever be a DUPLICATE -- never an invented sample.
  s.addRule("AT+CGPSINFO", cgpsProbeAt(startSecond));
  s.addRule("AT+CGNSSINFO",
            cgnssOverride != nullptr
                ? std::string(cgnssOverride)
                : cgnssMatchedAt(startSecond, 0.0, 0.0, 1.0, decimalForm));
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

tracker::Step runStep(ScriptedStream& s, const tracker::Config& cfg,
                      tracker::Status& st) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  return tracker::step(client, mockNow, mockDelay, cfg, st, nullptr, nullptr);
}

// --- Stage collector (validates the coordinate-free diagnostic lines) --------
std::vector<std::string> g_stages;
void collectStage(void* ctx, const char* stage) {
  static_cast<std::vector<std::string>*>(ctx)->push_back(std::string(stage));
}

}  // namespace

void setUp(void) { g_now = 0; }
void tearDown(void) {}

// ===========================================================================
// Pure policy
// ===========================================================================
static void test_elapsed_and_projection_are_wraparound_safe() {
  // Normal case.
  TEST_ASSERT_EQUAL_UINT32(1000u, trackpolicy::elapsedMs(5000u, 4000u));
  // millis() wrapped between the two readings (since = 2^32 - 500).
  const uint32_t baseMs = 0xFFFFFE0Cu;  // 2^32 - 500
  TEST_ASSERT_EQUAL_UINT32(1000u, trackpolicy::elapsedMs(500u, baseMs));

  // projectEpoch advances with time and survives the same wrap.
  TEST_ASSERT_EQUAL_UINT32(kFixEpoch + 1u,
                           trackpolicy::projectEpoch(kFixEpoch, baseMs, 500u));
  TEST_ASSERT_EQUAL_UINT32(0u, trackpolicy::projectEpoch(0u, 0u, 12345u));
}

static void test_classify_fresh_stale_future_and_missing_time() {
  trackpolicy::Cadence c;
  c.maxFixAgeSec = 900;
  c.futureTolSec = 30;
  const uint32_t now = kFixEpoch;

  TEST_ASSERT_EQUAL_INT((int)trackpolicy::FixFreshness::Fresh,
                        (int)trackpolicy::classifyFix(now, now, c));
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::FixFreshness::Fresh,
                        (int)trackpolicy::classifyFix(now - 100u, now, c));
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::FixFreshness::Stale,
                        (int)trackpolicy::classifyFix(now - 1000u, now, c));
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::FixFreshness::Fresh,
                        (int)trackpolicy::classifyFix(now + 10u, now, c));
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::FixFreshness::Future,
                        (int)trackpolicy::classifyFix(now + 100u, now, c));
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::FixFreshness::NoFixTime,
                        (int)trackpolicy::classifyFix(0u, now, c));
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::FixFreshness::NoReference,
                        (int)trackpolicy::classifyFix(now, 0u, c));

  TEST_ASSERT_TRUE(trackpolicy::isFresh(trackpolicy::FixFreshness::Fresh));
  TEST_ASSERT_FALSE(trackpolicy::isFresh(trackpolicy::FixFreshness::Stale));
}

static void test_send_gate_enforces_the_interval() {
  // Never sent -> always allowed.
  TEST_ASSERT_TRUE(trackpolicy::sendAllowed(0u, 0u, false, 60u));
  // Just sent -> blocked until 60 s have elapsed.
  TEST_ASSERT_FALSE(trackpolicy::sendAllowed(1000u, 1000u, true, 60u));
  TEST_ASSERT_FALSE(trackpolicy::sendAllowed(60099u, 1000u, true, 60u));
  TEST_ASSERT_TRUE(trackpolicy::sendAllowed(61000u, 1000u, true, 60u));
  // Wraparound-safe: last send just before the counter wrapped.
  TEST_ASSERT_FALSE(
      trackpolicy::sendAllowed(1000u, 0xFFFFFFFFu, true, 60u));  // ~2 ms later
  TEST_ASSERT_TRUE(
      trackpolicy::sendAllowed(61000u, 0xFFFFFFFFu, true, 60u));  // + ~61 s

  // timeUntilNextSendMs is bounded by the clip cap.
  TEST_ASSERT_EQUAL_UINT32(0u,
                           trackpolicy::timeUntilNextSendMs(61000u, 1000u, true, 60u, 5000u));
  TEST_ASSERT_EQUAL_UINT32(5000u,
                           trackpolicy::timeUntilNextSendMs(1000u, 1000u, true, 60u, 5000u));
  TEST_ASSERT_EQUAL_UINT32(1000u,
                           trackpolicy::timeUntilNextSendMs(1000u, 1000u, true, 60u, 1000u));
}

static void test_backoff_increases_and_is_capped() {
  TEST_ASSERT_EQUAL_UINT32(5000u, trackpolicy::backoffMs(5000u, 60000u, 0));
  TEST_ASSERT_EQUAL_UINT32(10000u, trackpolicy::backoffMs(5000u, 60000u, 1));
  TEST_ASSERT_EQUAL_UINT32(20000u, trackpolicy::backoffMs(5000u, 60000u, 2));
  TEST_ASSERT_EQUAL_UINT32(40000u, trackpolicy::backoffMs(5000u, 60000u, 3));
  TEST_ASSERT_EQUAL_UINT32(60000u, trackpolicy::backoffMs(5000u, 60000u, 4));
  TEST_ASSERT_EQUAL_UINT32(60000u, trackpolicy::backoffMs(5000u, 60000u, 50));
  // A cap below the base is raised to the base (never below it).
  TEST_ASSERT_EQUAL_UINT32(10000u, trackpolicy::backoffMs(10000u, 1000u, 3));
  TEST_ASSERT_EQUAL_UINT32(0u, trackpolicy::backoffMs(0u, 60000u, 3));
  TEST_ASSERT_EQUAL_UINT32(123u, trackpolicy::clipWait(9999u, 123u));
}

// ===========================================================================
// tracker::step integration (scripted stream)
// ===========================================================================
static void test_tracker_boot_is_computer_free_and_sends_once() {
  ScriptedStream s;
  addSuccessRules(s);
  tracker::Config cfg = testCfg();
  tracker::Status st;
  // The FIRST anchor needs THREE quality fixes (its own test below); seed it so
  // this test exercises exactly ONE send cycle.
  seedAnchor(st);

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)r);
  TEST_ASSERT_TRUE(st.handshakeOk);
  TEST_ASSERT_TRUE(st.contextVerified);
  TEST_ASSERT_TRUE(st.clockReady);
  TEST_ASSERT_TRUE(st.rootChecked);
  TEST_ASSERT_TRUE(st.rootOk);
  TEST_ASSERT_TRUE(st.haveReference);
  TEST_ASSERT_EQUAL_UINT32(kFixEpoch, st.refEpoch);  // UTC came from the GNSS fix
  TEST_ASSERT_EQUAL_UINT32(1u, st.successCount);
  TEST_ASSERT_EQUAL_UINT32(1u, st.attemptCount);
  TEST_ASSERT_FALSE(st.desynced);

  // NO laptop time feed is ever used; UTC/round-trip come from GNSS + TLS ctx 2.
  TEST_ASSERT_TRUE(s.tx().find("TIME_REQUEST") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("TIME:") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"sslversion\",2,3") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"authmode\",2,1") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"ignorelocaltime\",2,0") != std::string::npos);
  // The startup check is the ONLY web-root fetch; the position GET carries the id.
  TEST_ASSERT_TRUE(s.tx().find("id=tuareg660-01") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("id=tuareg660-01") != std::string::npos);
}

static void test_tracker_enforces_one_send_per_interval() {
  tracker::Config cfg = testCfg();
  tracker::Status st;
  seedAnchor(st);  // anchor building is covered by its own test
  st.gnssReadyCached = true;  // readiness out of scope: sample only
  st.contextVerified = true;
  st.clockReady = true;
  st.rootChecked = true;
  st.rootOk = true;
  st.haveReference = true;
  st.refEpoch = kFixEpoch;
  st.refMs = 0;
  const ScriptedSample one[1] = {{0.0, 0.0, 1.0}};

  // PARKED cycle 1: a sample with its OWN GNSS time, then ONE send.
  ScriptedStream s1;
  addAnchorCycleRules(s1, one, 1, 5);
  g_now = 0;
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s1, cfg, st));
  TEST_ASSERT_EQUAL_UINT32(1u, st.successCount);
  TEST_ASSERT_EQUAL_UINT32(60u, st.lastEffectiveSendIntervalSec);  // the PARK cadence

  // Immediately again: the cadence gate refuses (no HTTP round trip at all), even
  // though the GNSS time has advanced and a newer point could be sampled.
  g_now += 1000u;
  ScriptedStream s2;
  addAnchorCycleRules(s2, one, 1, 10);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::NotDue, (int)runStep(s2, cfg, st));
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)countOccurrences(s2.tx(), "AT+HTTPINIT"));
  TEST_ASSERT_EQUAL_UINT32(1u, st.successCount);

  // Advance past the PARK interval: a second, fresh position is sent.
  g_now += 61000u;
  ScriptedStream s3;
  addAnchorCycleRules(s3, one, 1, 70);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s3, cfg, st));
  TEST_ASSERT_EQUAL_UINT32(2u, st.successCount);
  TEST_ASSERT_EQUAL_UINT32(2u, st.attemptCount);
}

static void test_tracker_desync_stops_without_sending() {
  ScriptedStream s;
  addDesyncRules(s);
  tracker::Config cfg = testCfg();
  tracker::Status st;

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Desynced, (int)r);
  TEST_ASSERT_TRUE(st.desynced);
  TEST_ASSERT_FALSE(st.hasSent);
  TEST_ASSERT_EQUAL_UINT32(0u, st.successCount);
  // Nothing follows the desync: no HTTP command, no position.
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("id=") == std::string::npos);
}

static void test_tracker_retries_after_fix_loss_and_re_acquires() {
  tracker::Config cfg = testCfg();
  tracker::Status st;
  seedAnchor(st);  // anchor building is covered by its own test

  // Cycle 1: engine ON but NO fix -> FixUnavailable, nothing sent, GNSS left on.
  ScriptedStream s1;
  addNoFixRules(s1);
  const tracker::Step r1 = runStep(s1, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)r1);
  TEST_ASSERT_FALSE(st.desynced);
  TEST_ASSERT_FALSE(st.hasSent);
  TEST_ASSERT_TRUE(s1.tx().find("AT+HTTPINIT") == std::string::npos);
  TEST_ASSERT_TRUE(s1.tx().find("TIME_REQUEST") == std::string::npos);

  // Cycle 2: a fix is available -> the tracker re-acquires and sends.
  ScriptedStream s2;
  addSuccessRules(s2);
  const tracker::Step r2 = runStep(s2, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)r2);
  TEST_ASSERT_TRUE(st.haveReference);
  TEST_ASSERT_EQUAL_UINT32(kFixEpoch, st.refEpoch);
  TEST_ASSERT_EQUAL_UINT32(1u, st.successCount);
  TEST_ASSERT_TRUE(s2.tx().find("TIME_REQUEST") == std::string::npos);
}

// ---------------------------------------------------------------------------
// Bounded GNSS recovery: a single poll timeout must NOT become a permanent stop.
// ---------------------------------------------------------------------------
static void test_tracker_gnss_budget_expiry_is_a_controlled_retry() {
  ScriptedStream s;
  addNoFixRules(s);
  tracker::Config cfg = testCfg();
  cfg.gnssMaxWaitMs = 800;  // short budget: the search must END, not desync
  tracker::Status st;

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)r);
  TEST_ASSERT_FALSE(st.desynced);
  TEST_ASSERT_FALSE(st.hasSent);
  TEST_ASSERT_EQUAL_UINT32(0u, st.successCount);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
}

static void test_tracker_resync_after_poll_timeout_keeps_tracking() {
  ScriptedStream s;
  addResyncSuccessRules(s);
  tracker::Config cfg = testCfg();
  tracker::Status st;
  seedAnchor(st);  // anchor building is covered by its own test

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)r);
  TEST_ASSERT_FALSE(st.desynced);
  TEST_ASSERT_TRUE(st.contextVerified);
  TEST_ASSERT_TRUE(st.haveReference);
  TEST_ASSERT_EQUAL_UINT32(kFixEpoch, st.refEpoch);
  TEST_ASSERT_EQUAL_UINT32(1u, st.successCount);
  TEST_ASSERT_TRUE(s.tx().find("id=tuareg660-01") != std::string::npos);
  // The search continued after the transient timeout (>= 2 polls happened).
  TEST_ASSERT_TRUE(countOccurrences(s.tx(), "AT+CGPSINFO") >= 2u);
}

static void test_tracker_resync_failure_stops_desynced_without_sending() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR=1", "+CGNSSPWR: READY!\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 0\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "", 0, std::string(), false, /*once=*/true);  // poll timeout
  s.addRule("ATE0", "OK\r\n");
  // Every "AT" carries a STALE payload before its OK: sync is never re-proven.
  s.addRule("AT", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n", 0, std::string(), /*exact=*/true);

  tracker::Config cfg = testCfg();
  tracker::Status st;

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Desynced, (int)r);
  TEST_ASSERT_TRUE(st.desynced);
  TEST_ASSERT_FALSE(st.hasSent);
  TEST_ASSERT_EQUAL_UINT32(0u, st.successCount);
  // Nothing was attempted over HTTP after the honest desync.
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("id=") == std::string::npos);
}

// ---------------------------------------------------------------------------
// The proven end-of-budget defect: a poll must NEVER be sent with a TRUNCATED
// timeout (which cannot succeed and would latch a spurious desync + resync).
// ---------------------------------------------------------------------------
static void test_gnss_never_starts_a_poll_with_a_truncated_timeout() {
  ScriptedStream s;
  addNoFixRules(s);
  tracker::Config cfg = testCfg();
  cfg.gnssMaxWaitMs = 200;      // the WHOLE budget fits less than one timeout
  cfg.commandTimeoutMs = 5000;  // so a full-length poll can never fit -> 0 polls
  cfg.gnssPollIntervalMs = 10;
  tracker::Status st;

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)r);
  TEST_ASSERT_FALSE(st.desynced);
  // No poll was started, and therefore NO spurious resync was needed.
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssPolls);
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssResyncs);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
}

static void test_gnss_no_fix_diagnostics_are_surfaced() {
  ScriptedStream s;
  addNoFixRules(s);
  tracker::Config cfg = testCfg();
  tracker::Status st;

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)r);
  TEST_ASSERT_FALSE(st.desynced);
  TEST_ASSERT_TRUE(st.gnssPolls >= 1u);
  TEST_ASSERT_TRUE(st.gnssNoFix >= 1u);
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssTimeouts);
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssResyncs);
  TEST_ASSERT_TRUE(st.gnssLastOutcome == "no-fix");
  // A well-formed "no fix" answer is NOT an error/overflow/busy condition.
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssErrors);
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssOverflows);
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssBusy);
}

static void test_gnss_malformed_diagnostics_are_coordinate_free() {
  ScriptedStream s;
  // Same structure as the passing "no fix" case (engine ON + a well-formed
  // AT+CGNSSINFO), but AT+CGPSINFO carries an OUT-OF-RANGE latitude (95 deg)
  // -> Malformed. Its diagnostic stage line must stay coordinate-free.
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO",
            "+CGPSINFO: 9555.2626,N,02919.8673,E,010124,120000.0,64.3,0.0,0.0\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  g_stages.clear();
  tracker::Config cfg = testCfg();
  tracker::Status st;
  AtClient client(s, mockNow, mockDelay, testLimits());
  const tracker::Step r =
      tracker::step(client, mockNow, mockDelay, cfg, st, collectStage, &g_stages);

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)r);
  TEST_ASSERT_FALSE(st.desynced);
  TEST_ASSERT_TRUE(st.gnssPolls >= 1u);
  TEST_ASSERT_TRUE(st.gnssMalformed >= 1u);
  TEST_ASSERT_TRUE(st.gnssLastOutcome == "malformed");
  // The malformed diagnostic must NOT leak the coordinate digits.
  bool sawMalformed = false;
  for (size_t i = 0; i < g_stages.size(); ++i) {
    const std::string& t = g_stages[i];
    if (t.find("malformed") != std::string::npos) {
      sawMalformed = true;
      TEST_ASSERT_TRUE(t.find("9555") == std::string::npos);
      TEST_ASSERT_TRUE(t.find("2919") == std::string::npos);
    }
  }
  TEST_ASSERT_TRUE(sawMalformed);
}

static void test_gnss_periodic_status_is_emitted_and_coordinate_free() {
  ScriptedStream s;
  addNoFixRules(s);
  g_stages.clear();
  gnsstime::Plan p;
  p.maxWaitMs = 400;
  p.pollIntervalMs = 40;
  p.commandTimeoutMs = 40;
  p.powerTimeoutMs = 40;
  p.readyWaitMs = 20;
  p.probeTimeoutMs = 40;
  p.retries = 0;
  p.statusIntervalMs = 100;  // emit the short status ~every 100 ms

  AtClient client(s, mockNow, mockDelay, testLimits());
  gnsstime::Result out;
  gnsstime::run(client, mockNow, mockDelay, p, out, collectStage, &g_stages);

  TEST_ASSERT_TRUE(out.wellFormedNoFix >= 1u);
  TEST_ASSERT_TRUE(out.statusReports >= 1u);
  bool sawWait = false;
  for (size_t i = 0; i < g_stages.size(); ++i) {
    const std::string& t = g_stages[i];
    if (t.find("AT+CGPSINFO wait:") != std::string::npos) {
      sawWait = true;
      TEST_ASSERT_TRUE(t.find("CGPSINFO:") == std::string::npos);  // no raw line
      TEST_ASSERT_TRUE(t.find("no-fix") != std::string::npos);     // short outcome
    }
  }
  TEST_ASSERT_TRUE(sawWait);
}

// ---------------------------------------------------------------------------
// GNSS readiness diagnostics + the proven "not ready -> ERROR storm" defect.
// ---------------------------------------------------------------------------
static void test_gnss_readiness_diagnostics_are_surfaced() {
  ScriptedStream s;
  addSuccessRules(s);  // engine ON, readiness probes answered, then a fix
  tracker::Config cfg = testCfg();
  tracker::Status st;
  seedAnchor(st);  // anchor building is covered by its own test

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)r);
  TEST_ASSERT_EQUAL_INT(1, st.gnssInitialPowerState);  // initially ON
  TEST_ASSERT_FALSE(st.gnssPowerOnSent);               // no redundant power-on
  TEST_ASSERT_TRUE(st.gnssProbeAnswered);
  TEST_ASSERT_FALSE(st.gnssErrorStorm);
  TEST_ASSERT_TRUE(st.gnssReadiness.rfind("ready (", 0) == 0);
}

static void test_gnss_not_ready_skips_the_long_poll() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 0\r\nOK\r\n");  // engine OFF
  s.addRule("AT+CGNSSPWR=1", "OK\r\n");                // accepted, NO READY URC
  s.addRule("AT+CGPSINFO", "+CME ERROR: 3\r\n");       // readiness probe REJECTED
  s.addRule("AT+CGNSSINFO", "+CME ERROR: 3\r\n");      // readiness probe REJECTED
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  tracker::Config cfg = testCfg();  // gnssAllowRecovery == false
  tracker::Status st;
  const tracker::Step r = runStep(s, cfg, st);

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::NotReady, (int)r);
  TEST_ASSERT_FALSE(st.desynced);          // a terminal ERROR is NOT a desync
  TEST_ASSERT_FALSE(st.contextVerified);   // no position path was entered
  TEST_ASSERT_TRUE(st.gnssReadiness.find("NOT ready") != std::string::npos);
  TEST_ASSERT_EQUAL_INT(0, st.gnssInitialPowerState);
  TEST_ASSERT_TRUE(st.gnssPowerOnSent);    // the initial OFF -> ON was sent
  // The bounded poll was SKIPPED entirely: no 10-minute ERROR storm.
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssPolls);
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssErrors);
  TEST_ASSERT_FALSE(st.gnssErrorStorm);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
}

static void test_gnss_ready_then_error_storm_stops_early() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");  // engine ON
  s.addRule("AT+CGPSINFO", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n", 0, std::string(),
            false, /*once=*/true);                       // readiness probe answers
  s.addRule("AT+CGNSSINFO", "OK\r\n");
  s.addRule("AT+CGPSINFO", "+CME ERROR: 3\r\n");         // EVERY poll is a terminal ERROR
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  tracker::Config cfg = testCfg();
  cfg.gnssMaxWaitMs = 600000;  // a LONG budget: the storm must stop it early anyway
  tracker::Status st;
  const tracker::Step r = runStep(s, cfg, st);

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::NotReady, (int)r);
  TEST_ASSERT_FALSE(st.desynced);
  TEST_ASSERT_TRUE(st.gnssReadiness.rfind("ready (", 0) == 0);
  TEST_ASSERT_TRUE(st.gnssErrorStorm);
  TEST_ASSERT_TRUE(st.gnssErrors >= 5u);
  // Stopped after a handful of polls, NOT after the whole (<=10 min) budget.
  TEST_ASSERT_TRUE(st.gnssPolls >= 5u && st.gnssPolls <= 8u);
  TEST_ASSERT_EQUAL_UINT32(0u, st.gnssTimeouts);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
}

// ---------------------------------------------------------------------------
// The controlled startup recovery: ONCE per boot, OFF verified before ON again.
// ---------------------------------------------------------------------------
static void test_tracker_first_readiness_failure_uses_one_recovery() {
  ScriptedStream s;
  addRecoverySuccessRules(s);
  tracker::Config cfg = testCfg();
  cfg.gnssAllowRecovery = true;  // enable the ONE startup recovery
  tracker::Status st;
  seedAnchor(st);  // anchor building is covered by its own test

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)r);
  TEST_ASSERT_TRUE(st.haveReference);
  TEST_ASSERT_TRUE(st.gnssRecoveryUsed);
  TEST_ASSERT_FALSE(st.gnssRecoveryAvailable);  // the budget is spent
  // Exactly ONE controlled power-cycle: OFF once, ON again once.
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(s.tx(), "AT+CGNSSPWR=0"));
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(s.tx(), "AT+CGNSSPWR=1"));
  TEST_ASSERT_EQUAL_INT(1, st.gnssInitialPowerState);  // initially ON
  TEST_ASSERT_EQUAL_INT(0, st.gnssProbeCgps);          // both probes were rejected
  TEST_ASSERT_EQUAL_INT(0, st.gnssProbeCgnss);
  TEST_ASSERT_TRUE(st.gnssReadiness.rfind("ready (", 0) == 0);
}

static void test_tracker_recovery_is_used_at_most_once_per_boot() {
  tracker::Config cfg = testCfg();
  cfg.gnssAllowRecovery = true;
  tracker::Status st;  // ONE Status for the whole "boot"
  seedAnchor(st);      // anchor building is covered by its own test

  // Cycle 1: one recovery -> fix -> sent; the budget is spent.
  ScriptedStream s1;
  addRecoverySuccessRules(s1);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s1, cfg, st));
  TEST_ASSERT_TRUE(st.gnssRecoveryUsed);
  TEST_ASSERT_FALSE(st.gnssRecoveryAvailable);

  // Make cycle 2 due.
  g_now += 61000u;

  // Cycle 2: the same failing engine, but the budget is SPENT -> NO power-cycle.
  ScriptedStream s2;
  s2.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s2.addRule("AT+CGPSINFO", "+CME ERROR: 3\r\n");
  s2.addRule("AT+CGNSSINFO", "+CME ERROR: 3\r\n");
  s2.addRule("ATE0", "OK\r\n");
  s2.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
  const tracker::Step r2 = runStep(s2, cfg, st);

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::NotReady, (int)r2);
  // NO power command may be sent once the single recovery is spent.
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)countOccurrences(s2.tx(), "AT+CGNSSPWR=0"));
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)countOccurrences(s2.tx(), "AT+CGNSSPWR=1"));
  TEST_ASSERT_TRUE(st.gnssReadiness.find("NOT ready") != std::string::npos);
}

// A fresh boot must start with the ONE controlled power-cycle AVAILABLE: the
// budget lives in Status and is only spent when a recovery actually runs.
static void test_recovery_budget_is_available_on_a_fresh_boot() {
  tracker::Status st;  // ONE Status for a whole "boot"
  TEST_ASSERT_TRUE(st.gnssRecoveryAvailable);
  TEST_ASSERT_FALSE(st.gnssRecoveryUsed);
}

// The real-hardware sequence (initial ON + BOTH probes rejected) must produce
// EXACTLY one power-cycle in the correct ORDER: OFF -> confirm OFF -> ON again.
static void test_recovery_power_cycle_is_off_confirm_then_on() {
  ScriptedStream s;
  addRecoverySuccessRules(s);
  tracker::Config cfg = testCfg();
  cfg.gnssAllowRecovery = true;
  tracker::Status st;
  seedAnchor(st);  // anchor building is covered by its own test

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s, cfg, st));
  const std::string tx = s.tx();

  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(tx, "AT+CGNSSPWR=0"));
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(tx, "AT+CGNSSPWR=1"));

  const size_t off = tx.find("AT+CGNSSPWR=0");
  const size_t on = tx.find("AT+CGNSSPWR=1");
  TEST_ASSERT_TRUE(off != std::string::npos);
  TEST_ASSERT_TRUE(on != std::string::npos);
  TEST_ASSERT_TRUE(off < on);  // OFF strictly before ON again
  // An OFF-CONFIRM (AT+CGNSSPWR?) sits BETWEEN the OFF and the ON-again.
  const size_t confirm = tx.find("AT+CGNSSPWR?", off);
  TEST_ASSERT_TRUE(confirm != std::string::npos);
  TEST_ASSERT_TRUE(confirm < on);

  TEST_ASSERT_TRUE(st.gnssRecoveryUsed);
  TEST_ASSERT_FALSE(st.gnssRecoveryAvailable);
}

// Even with recovery ARMED, a desynchronised AT channel must send NO power
// command at all (OFF confirmation can never be trusted on a lost link).
static void test_recovery_desync_sends_no_power_command() {
  ScriptedStream s;
  addDesyncRules(s);  // only AT/ATE0 answer; AT+CGNSSPWR? times out -> desync
  tracker::Config cfg = testCfg();
  cfg.gnssAllowRecovery = true;
  tracker::Status st;

  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Desynced, (int)r);
  TEST_ASSERT_TRUE(st.desynced);
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)countOccurrences(s.tx(), "AT+CGNSSPWR=0"));
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)countOccurrences(s.tx(), "AT+CGNSSPWR=1"));
  TEST_ASSERT_FALSE(st.gnssRecoveryUsed);  // no budget spent on a desynced channel
}

// After the ONE recovery makes the engine READY, the quality path must keep
// working: FIVE DISTINCT-GNSS-time matched samples build the anchor and the send
// happens -- with NO second power-cycle.
static void test_recovery_then_quality_samples_build_the_anchor() {
  tracker::Config cfg = testCfg();
  cfg.gnssAllowRecovery = true;
  tracker::Status st;  // fresh boot: NO seedAnchor

  // Cycle 1: recovery runs (initial ON + both probes rejected), then ONE matched
  // quality sample arrives -> 1/5 distinct times; nothing is sent yet.
  ScriptedStream s1;
  addRecoverySuccessRules(s1);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable,
                        (int)runStep(s1, cfg, st));
  TEST_ASSERT_TRUE(st.gnssRecoveryUsed);        // the ONE recovery ran
  TEST_ASSERT_FALSE(st.gnssRecoveryAvailable);  // and is spent
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(s1.tx(), "AT+CGNSSPWR=0"));
  TEST_ASSERT_FALSE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(1u, st.anchor.count);

  // Cycles 2-5: ONE more DISTINCT GNSS time each -- the per-call goal is ONE, so
  // the five-sample window is completed ACROSS calls and the recovery budget is
  // never spent twice.
  const ScriptedSample more[4] = {
      {0.0, 0.0, 1.0}, {1.0, 0.0, 1.1}, {0.0, 1.0, 1.2}, {1.0, 1.0, 0.9}};
  tracker::Step last = tracker::Step::FixUnavailable;
  for (unsigned i = 0; i < 4; ++i) {
    ScriptedStream si;
    addAnchorCycleRules(si, &more[i], 1, static_cast<int>(1 + i),
                        /*decimalForm=*/false, /*cgnssOverride=*/nullptr,
                        /*sparePolls=*/0);
    last = runStep(si, cfg, st);
    // The spent budget is never reset: no second power-cycle in later cycles.
    TEST_ASSERT_EQUAL_UINT32(0u,
                             (uint32_t)countOccurrences(si.tx(), "AT+CGNSSPWR=0"));
  }
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)last);
  TEST_ASSERT_TRUE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(5u, st.anchor.count);
  TEST_ASSERT_TRUE(st.movement.hasAnchor);
}

// ===========================================================================
// Stationary filtering (pure policy: GNSS drift must not become a fake line)
// ===========================================================================
static void test_movement_first_fix_anchors_and_reports() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  const trackpolicy::MovementResult r =
      trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::First, (int)r.decision);
  TEST_ASSERT_TRUE(r.reportFix);
  TEST_ASSERT_FALSE(r.reportAnchor);
  TEST_ASSERT_TRUE(st.hasAnchor);
  TEST_ASSERT_EQUAL_DOUBLE(41.0, st.anchorLat);
  TEST_ASSERT_EQUAL_DOUBLE(29.0, st.anchorLon);
}

static void test_movement_kml_drift_pattern_stays_at_anchor() {
  // The 11-point KML pattern: consecutive jumps of 3.3-21.0 m and a 31.3 m
  // spread. Once anchored, every point must stay STATIONARY-ANCHORED.
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  const double baseLat = 41.0, baseLon = 29.0;
  (void)trackpolicy::evaluateMovement(mvFix(baseLat, baseLon, true, 0.0), th, st);

  const double pts[10][2] = {
      {3.3, 0.0},  {0.0, 7.0},   {12.0, 0.0}, {0.0, 18.0}, {24.0, 0.0},
      {0.0, 31.3}, {5.0, 5.0},   {15.0, 15.0}, {28.0, 0.0}, {21.0, 0.0}};
  for (int i = 0; i < 10; ++i) {
    const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
        mvOffset(baseLat, baseLon, pts[i][0], pts[i][1]), th, st);
    TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                          (int)r.decision);
    TEST_ASSERT_TRUE(r.reportAnchor);
    TEST_ASSERT_FALSE(r.reportFix);
  }
  // A 31.3 m drift is still under the 35 m radius: the anchor never moved.
  TEST_ASSERT_EQUAL_DOUBLE(baseLat, st.anchorLat);
  TEST_ASSERT_EQUAL_DOUBLE(baseLon, st.anchorLon);
}

static void test_movement_high_speed_alone_never_moves_the_anchor() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  // A 20 m drift reported at 10 km/h: INSIDE the radius -> STATIONARY-ANCHORED.
  const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 20.0, 0.0, true, 10.0, 1060u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                        (int)r.decision);
  TEST_ASSERT_TRUE(r.reportAnchor);
  TEST_ASSERT_EQUAL_DOUBLE(41.0, st.anchorLat);
}

static void test_movement_three_valid_samples_confirm() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  // THREE consecutive consistent samples (100 m steps, 60 s, 6 km/h) outside the
  // anchor -> MOVING-CONFIRMED.
  const trackpolicy::MovementResult r1 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 100.0, true, 10.0, 1000u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)r1.decision);
  const trackpolicy::MovementResult r2 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 200.0, true, 10.0, 1060u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)r2.decision);
  TEST_ASSERT_FALSE(st.moving);
  const trackpolicy::MovementResult r3 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 300.0, true, 10.0, 1120u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MovingConfirmed,
                        (int)r3.decision);
  TEST_ASSERT_TRUE(r3.reportFix);
  TEST_ASSERT_TRUE(st.moving);
}

static void test_movement_two_samples_do_not_confirm() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 100.0, true, 10.0, 1000u), th, st);
  const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 200.0, true, 10.0, 1060u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)r.decision);
  TEST_ASSERT_FALSE(st.moving);
  TEST_ASSERT_EQUAL_UINT8(2u, st.moveCount);
}

static void test_movement_inconsistent_sample_restarts_the_run() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 100.0, true, 10.0, 1000u), th, st);
  // A step of only 3 m (< pairMinM 15) is inconsistent -> the run restarts.
  const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 103.0, true, 10.0, 1060u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)r.decision);
  TEST_ASSERT_EQUAL_UINT8(1u, st.moveCount);
}

static void test_movement_inside_return_clears_the_run() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 100.0, true, 10.0, 1000u), th, st);
  TEST_ASSERT_EQUAL_UINT8(1u, st.moveCount);
  // A fix back inside the radius stops the run and stays STATIONARY-ANCHORED.
  const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 10.0, true, 10.0, 1060u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                        (int)r.decision);
  TEST_ASSERT_EQUAL_UINT8(0u, st.moveCount);
}

static void test_movement_invalid_speed_alone_is_not_movement() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, false, 0.0), th, st);
  // Invalid speed carries NO proof: a 100 m jump is only a candidate.
  const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 100.0, 0.0, false, 0.0), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)r.decision);
  TEST_ASSERT_FALSE(r.reportFix);
  TEST_ASSERT_EQUAL_DOUBLE(41.0, st.anchorLat);
}

// ===========================================================================
// Initial anchor estimator: DISTINCT GNSS times, outlier rejection, bounded
// weights, honest failure. Every coordinate below is SYNTHETIC.
// ===========================================================================
trackpolicy::AnchorSample anchorSamp(double northM, double eastM, uint32_t epoch,
                                     double hdop = 1.0) {
  trackpolicy::AnchorSample s;
  s.lat = kBaseLat + northM / 111320.0;
  s.lon = kBaseLon + eastM / (111320.0 * std::cos(kBaseLat * kDegToRad));
  s.epoch = epoch;
  s.hdop = hdop;
  return s;
}

static void test_anchor_estimator_needs_five_distinct_times() {
  trackpolicy::AnchorThresholds th;  // defaults: goal 5, minKept 3
  trackpolicy::AnchorState stt;
  double lat = 0.0;
  double lon = 0.0;
  trackpolicy::AnchorEstimate e;
  // FOUR distinct GNSS times are NOT enough.
  for (uint32_t i = 0; i < 4; ++i) {
    e = trackpolicy::feedAnchorSample(anchorSamp(0.0, 0.0, 1000u + i), 0u, th, stt,
                                      lat, lon);
    TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::Collecting,
                          (int)e.outcome);
    TEST_ASSERT_FALSE(stt.hasAnchor);
  }
  TEST_ASSERT_EQUAL_UINT8(4u, e.acceptedSamples);
  // The FIFTH distinct time establishes the anchor.
  e = trackpolicy::feedAnchorSample(anchorSamp(0.0, 0.0, 1004u), 0u, th, stt, lat,
                                    lon);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::Established, (int)e.outcome);
  TEST_ASSERT_TRUE(stt.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(5u, e.acceptedSamples);
  TEST_ASSERT_EQUAL_UINT8(5u, e.keptSamples);
  TEST_ASSERT_EQUAL_UINT8(0u, e.outlierSamples);
  TEST_ASSERT_EQUAL_DOUBLE(kBaseLat, lat);
  TEST_ASSERT_EQUAL_DOUBLE(kBaseLon, lon);
}

static void test_anchor_estimator_never_counts_the_same_time_twice() {
  trackpolicy::AnchorThresholds th;
  trackpolicy::AnchorState stt;
  double lat = 0.0;
  double lon = 0.0;
  trackpolicy::AnchorEstimate e;
  // SIX feeds of ONE measurement (the same GNSS time) count ONCE: re-reading a
  // fix is not new evidence and may not fake a five-sample cluster.
  for (int i = 0; i < 6; ++i) {
    e = trackpolicy::feedAnchorSample(anchorSamp(0.0, 0.0, 1000u), 0u, th, stt, lat,
                                      lon);
  }
  TEST_ASSERT_FALSE(stt.hasAnchor);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::Collecting, (int)e.outcome);
  TEST_ASSERT_EQUAL_UINT8(1u, e.acceptedSamples);
  TEST_ASSERT_EQUAL_UINT8(5u, e.duplicateSamples);
  // A sample with NO valid GNSS time can never prove a DISTINCT measurement.
  e = trackpolicy::feedAnchorSample(anchorSamp(0.0, 0.0, 0u), 0u, th, stt, lat, lon);
  TEST_ASSERT_EQUAL_UINT8(1u, e.acceptedSamples);
  TEST_ASSERT_EQUAL_UINT8(1u, e.untimedSamples);
  TEST_ASSERT_FALSE(stt.hasAnchor);
}

static void test_anchor_estimator_drops_an_outlier_without_being_dragged() {
  trackpolicy::AnchorThresholds th;
  trackpolicy::AnchorState stt;
  double lat = 0.0;
  double lon = 0.0;
  // FOUR tight samples within 2 m plus ONE ~40 m east: the outlier must be
  // dropped and the anchor must NOT be dragged towards it.
  const double east[5] = {0.0, 2.0, -2.0, 0.0, 40.0};
  const double north[5] = {0.0, 0.0, 0.0, 2.0, 0.0};
  trackpolicy::AnchorEstimate e;
  for (uint32_t i = 0; i < 5; ++i) {
    e = trackpolicy::feedAnchorSample(anchorSamp(north[i], east[i], 2000u + i), 0u,
                                      th, stt, lat, lon);
  }
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::Established, (int)e.outcome);
  TEST_ASSERT_EQUAL_UINT8(1u, e.outlierSamples);
  TEST_ASSERT_EQUAL_UINT8(4u, e.keptSamples);
  TEST_ASSERT_TRUE(e.rejectedM > 30.0);
  // Without rejection the mean would sit 8 m east (40/5); it must stay under 3 m.
  const double d = trackpolicy::haversineMeters(kBaseLat, kBaseLon, lat, lon);
  TEST_ASSERT_TRUE(d < 3.0);
}

static void test_anchor_estimator_refuses_an_inconsistent_set() {
  trackpolicy::AnchorThresholds th;
  // This caller demands FOUR consistent samples (the default is three) so the
  // "too few consistent samples" guard is REACHABLE: with the default goal 5 and
  // minKept 3 the MAD rule mathematically keeps at least ceil(5/2) = 3 samples,
  // so for the default configuration it is the SPREAD bound below that protects
  // the anchor. Both guards are exercised here.
  th.minKept = 4;
  double lat = 0.0;
  double lon = 0.0;
  // (a) Three of five samples sit 30 m off while two sit on the centre: after the
  // MAD rule only THREE consistent samples remain (< 4) -> NO anchor, DISCARDED.
  trackpolicy::AnchorState st1;
  const double eastA[5] = {0.0, 0.0, 30.0, 30.0, 30.0};
  trackpolicy::AnchorEstimate e1;
  for (uint32_t i = 0; i < 5; ++i) {
    e1 = trackpolicy::feedAnchorSample(anchorSamp(0.0, eastA[i], 3000u + i), 0u, th,
                                       st1, lat, lon);
  }
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::InsufficientSet,
                        (int)e1.outcome);
  TEST_ASSERT_FALSE(st1.hasAnchor);
  TEST_ASSERT_TRUE(e1.keptSamples < th.minKept);
  TEST_ASSERT_EQUAL_UINT8(0u, st1.count);  // the window was DISCARDED

  // (b) Five samples spread over ~200 m pass the MAD rule but violate the hard
  // spread bound -> NO anchor either.
  trackpolicy::AnchorState st2;
  trackpolicy::AnchorEstimate e2;
  for (uint32_t i = 0; i < 5; ++i) {
    e2 = trackpolicy::feedAnchorSample(
        anchorSamp(0.0, static_cast<double>(i) * 50.0, 4000u + i), 0u, th, st2, lat,
        lon);
  }
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::InsufficientSet,
                        (int)e2.outcome);
  TEST_ASSERT_FALSE(st2.hasAnchor);
  TEST_ASSERT_TRUE(e2.spreadM > th.maxSpreadM);
}

static void test_anchor_estimator_expires_a_stale_window() {
  trackpolicy::AnchorThresholds th;
  th.windowMs = 10000;
  trackpolicy::AnchorState stt;
  double lat = 0.0;
  double lon = 0.0;
  trackpolicy::AnchorEstimate e = trackpolicy::feedAnchorSample(
      anchorSamp(0.0, 0.0, 5000u), 0u, th, stt, lat, lon);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::Collecting, (int)e.outcome);
  e = trackpolicy::feedAnchorSample(anchorSamp(0.0, 0.0, 5001u), 0u, th, stt, lat,
                                    lon);
  TEST_ASSERT_EQUAL_UINT8(2u, e.acceptedSamples);
  // The third sample arrives AFTER the window budget: the stale window is
  // DISCARDED and a FRESH one starts with this sample.
  e = trackpolicy::feedAnchorSample(anchorSamp(0.0, 0.0, 5002u), 20000u, th, stt,
                                    lat, lon);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::WindowExpired,
                        (int)e.outcome);
  TEST_ASSERT_FALSE(stt.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(1u, e.acceptedSamples);
  TEST_ASSERT_EQUAL_UINT8(1u, stt.count);
}

static void test_anchor_estimator_bounds_the_window_by_sample_times() {
  trackpolicy::AnchorThresholds th;
  th.windowMs = 10000;  // 10 s of MEASURED time
  trackpolicy::AnchorState stt;
  double lat = 0.0;
  double lon = 0.0;
  trackpolicy::AnchorEstimate e = trackpolicy::feedAnchorSample(
      anchorSamp(0.0, 0.0, 1000u), 0u, th, stt, lat, lon);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::Collecting, (int)e.outcome);
  e = trackpolicy::feedAnchorSample(anchorSamp(0.0, 0.0, 1005u), 0u, th, stt, lat,
                                    lon);
  TEST_ASSERT_EQUAL_UINT8(2u, e.acceptedSamples);
  // A third sample whose OWN verified time is 30 s later would make the window span
  // 30 s > 10 s: the window is DISCARDED and restarted from THIS sample -- a
  // late/old measurement never WIDENS the window it lands in.
  e = trackpolicy::feedAnchorSample(anchorSamp(0.0, 0.0, 1030u), 0u, th, stt, lat,
                                    lon);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::WindowExpired,
                        (int)e.outcome);
  TEST_ASSERT_EQUAL_UINT8(1u, e.acceptedSamples);
  TEST_ASSERT_EQUAL_UINT8(1u, stt.count);
  TEST_ASSERT_FALSE(stt.hasAnchor);
}

static void test_anchor_estimator_caps_one_samples_weight() {
  trackpolicy::AnchorThresholds th;
  trackpolicy::AnchorState stt;
  double lat = 0.0;
  double lon = 0.0;
  // FOUR samples with a POOR HDOP (5.0) within 3 m of the base point plus ONE
  // further north with a very GOOD HDOP (0.1). Unbounded weighting (1/hdop^2)
  // would put ~91% of the weight on that ONE sample (~3.8 m north); the cap must
  // limit it to half, so no single fix can dictate the anchor.
  const double north[5] = {0.0, 1.0, 2.0, 3.0, 4.0};
  const double hdop[5] = {5.0, 5.0, 5.0, 5.0, 0.1};
  trackpolicy::AnchorEstimate e;
  for (uint32_t i = 0; i < 5; ++i) {
    e = trackpolicy::feedAnchorSample(anchorSamp(north[i], 0.0, 6000u + i, hdop[i]),
                                      0u, th, stt, lat, lon);
  }
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::AnchorOutcome::Established, (int)e.outcome);
  TEST_ASSERT_EQUAL_UINT8(5u, e.keptSamples);
  TEST_ASSERT_EQUAL_UINT8(0u, e.outlierSamples);
  const double d = trackpolicy::haversineMeters(kBaseLat, kBaseLon, lat, lon);
  TEST_ASSERT_TRUE(d <= 3.0);  // unbounded weighting would give ~3.8 m
  TEST_ASSERT_TRUE(d >= 2.0);  // ... but the better sample still counts
}

static void test_movement_three_clustered_low_speed_relocates() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  // Three LOW-speed fixes ~200 m away, clustered within 20 m, ordered timestamps.
  const trackpolicy::MovementResult r1 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 200.0, false, 0.0, 1060u), th, st);
  const trackpolicy::MovementResult r2 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 5.0, 205.0, false, 0.0, 1120u), th, st);
  const trackpolicy::MovementResult r3 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, -5.0, 210.0, false, 0.0, 1180u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)r1.decision);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)r2.decision);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::RelocatedStationary,
                        (int)r3.decision);
  TEST_ASSERT_TRUE(r3.reportAnchor);
  TEST_ASSERT_EQUAL_DOUBLE(41.0 + 205.0 / 111320.0, st.anchorLat);
}

static void test_movement_moving_mode_exits_after_two_calm() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  // Confirm movement with THREE consistent samples (6 km/h).
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 100.0, true, 10.0, 1000u), th, st);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 200.0, true, 10.0, 1060u), th, st);
  const trackpolicy::MovementResult rc = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 300.0, true, 10.0, 1120u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MovingConfirmed,
                        (int)rc.decision);
  // Moving continues while the DERIVED speed >= 2 km/h (another 100 m step).
  const trackpolicy::MovementResult rm = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 400.0, true, 0.0, 1180u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::Moving,
                        (int)rm.decision);
  // Two consecutive CALM cycles exit moving.
  const trackpolicy::MovementResult c1 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 410.0, true, 0.0, 1240u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                        (int)c1.decision);
  TEST_ASSERT_TRUE(st.moving);
  const trackpolicy::MovementResult c2 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 412.0, true, 0.0, 1300u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                        (int)c2.decision);
  TEST_ASSERT_FALSE(st.moving);
  TEST_ASSERT_EQUAL_DOUBLE(41.0 + 400.0 / 111320.0, st.anchorLat);
}

// ===========================================================================
// Stationary filtering end-to-end (tracker): anchor + advancing timestamp
// ===========================================================================
static void test_tracker_stationary_reports_anchor_with_new_timestamp() {
  tracker::Config cfg = testCfg();
  tracker::Status st;

  // Cycles 1-5: ONE DISTINCT-GNSS-time matched quality sample per call builds the
  // anchor (never a single fix, and never one over-long acquisition), then the
  // fixed point is reported STATIONARY-ANCHORED.
  const ScriptedSample pts[5] = {{0.0, 0.0, 1.0},  {1.0, 0.0, 1.0},
                                 {-1.0, 0.0, 1.0}, {0.0, 1.0, 1.0},
                                 {0.0, -1.0, 1.0}};
  tracker::Step lastStep = tracker::Step::FixUnavailable;
  for (unsigned i = 0; i < 5; ++i) {
    ScriptedStream si;
    addAnchorCycleRules(si, &pts[i], 1, static_cast<int>(i),
                        /*decimalForm=*/false, /*cgnssOverride=*/nullptr,
                        /*sparePolls=*/0);
    lastStep = runStep(si, cfg, st);
  }
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)lastStep);
  TEST_ASSERT_TRUE(st.anchor.hasAnchor);
  TEST_ASSERT_TRUE(st.movement.hasAnchor);
  TEST_ASSERT_TRUE(st.lastMovementDecision == "STATIONARY-ANCHORED");
  // With EQUAL HDOP weights over a symmetric cluster the weighted mean sits ON
  // the synthetic base point (well under a metre). The 6-decimal URL text is NOT
  // used as the accuracy check: it is a display format, not a measurement.
  TEST_ASSERT_TRUE(trackpolicy::haversineMeters(kBaseLat, kBaseLon,
                                                st.anchor.anchorLat,
                                                st.anchor.anchorLon) < 0.5);
  const double anchorLat = st.anchor.anchorLat;
  const double anchorLon = st.anchor.anchorLon;

  // Make the next send due (the 60 s cadence gate).
  g_now += 61000u;

  // Cycle 4: a ~15 m drift reported at a NOISY 3.7 km/h (>= 3) -> STATIONARY-
  // ANCHORED (inside the radius, the speed alone never moves the anchor). The
  // ANCHOR point is reported with the NEW timestamp (00:01:00 -> +60 s), speed
  // forced to 0, and NO bearing/altitude. The drifting coordinate is NOT sent.
  ScriptedStream s4;
  addDriftCycleRules(s4);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s4, cfg, st));
  TEST_ASSERT_TRUE(st.lastMovementDecision == "STATIONARY-ANCHORED");
  // The evaluated fix REALLY was the ~15 m drift (so the stationary decision is
  // not vacuous), and the reported point is the ANCHOR, never the drifting fix.
  TEST_ASSERT_TRUE_MESSAGE(
      st.lastMovementDistanceM > 14.0 && st.lastMovementDistanceM < 16.0,
      (std::string("decision=") + st.lastMovementDecision +
       " dist=" + std::to_string(st.lastMovementDistanceM))
          .c_str());
  TEST_ASSERT_TRUE(s4.tx().find("lat=41.000") != std::string::npos);
  TEST_ASSERT_TRUE(s4.tx().find("lat=41.000135") == std::string::npos);  // drift NOT sent
  // ... and the anchor itself never moved.
  TEST_ASSERT_EQUAL_DOUBLE(anchorLat, st.anchor.anchorLat);
  TEST_ASSERT_EQUAL_DOUBLE(anchorLon, st.anchor.anchorLon);
  TEST_ASSERT_TRUE(s4.tx().find("timestamp=1704067260") != std::string::npos);
  TEST_ASSERT_TRUE(s4.tx().find("speed=0.00") != std::string::npos);
  TEST_ASSERT_TRUE(s4.tx().find("bearing=") == std::string::npos);
  TEST_ASSERT_TRUE(s4.tx().find("altitude=") == std::string::npos);
}

static void test_movement_hardware_sequence_never_moves_anchor() {
  // The REAL stationary sequence observed on the device: 8.3 / 13.5 / 24.8 /
  // 12.1 m drift (some reported at a NOISY speed), then a 62.1 m low-speed jump
  // and a single 57.1 m high-speed sample. NO raw drift point may be sent and the
  // anchor must stay put.
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  const double baseLat = 41.0, baseLon = 29.0;
  (void)trackpolicy::evaluateMovement(mvFix(baseLat, baseLon, true, 0.0, 1000u), th, st);

  const double driftM[4] = {8.3, 13.5, 24.8, 12.1};
  const double driftKmh[4] = {12.0, 0.0, 9.0, 3.5};  // noisy GNSS speed
  for (int i = 0; i < 4; ++i) {
    const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
        mvOffset(baseLat, baseLon, driftM[i], 0.0, true, driftKmh[i],
                 1000u + 60u * static_cast<uint32_t>(i + 1)),
        th, st);
    TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                          (int)r.decision);
    TEST_ASSERT_TRUE(r.reportAnchor);
    TEST_ASSERT_FALSE(r.reportFix);  // NO raw drift point is ever sent
  }
  TEST_ASSERT_EQUAL_DOUBLE(baseLat, st.anchorLat);
  TEST_ASSERT_EQUAL_DOUBLE(baseLon, st.anchorLon);

  // A 62.1 m LOW-speed jump -> MOVE-CANDIDATE (anchor reported, raw NOT sent).
  const trackpolicy::MovementResult rc = trackpolicy::evaluateMovement(
      mvOffset(baseLat, baseLon, 62.1, 0.0, false, 0.0, 1300u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)rc.decision);
  TEST_ASSERT_TRUE(rc.reportAnchor);
  TEST_ASSERT_FALSE(rc.reportFix);

  // A SINGLE 57.1 m high-speed sample must NOT confirm (the candidate was low
  // speed): it only becomes a new candidate and the anchor stays put.
  const trackpolicy::MovementResult rh = trackpolicy::evaluateMovement(
      mvOffset(baseLat, baseLon, 57.1, 0.0, true, 12.0, 1360u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)rh.decision);
  TEST_ASSERT_FALSE(rh.reportFix);
  TEST_ASSERT_FALSE(st.moving);
  TEST_ASSERT_EQUAL_DOUBLE(baseLat, st.anchorLat);
}

static void test_movement_candidate_not_confirmed_by_a_single_high_speed() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  // A LOW-speed candidate 100 m out, t=1000.
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 100.0, false, 0.0, 1000u), th, st);
  // A later HIGH-speed fix (110 m out, +60 s) must NOT confirm; it only becomes a
  // new candidate (rule: a low/invalid-speed candidate never confirms).
  const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 110.0, true, 10.0, 1060u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MoveCandidate,
                        (int)r.decision);
  TEST_ASSERT_FALSE(r.reportFix);
  TEST_ASSERT_FALSE(st.moving);
  TEST_ASSERT_EQUAL_DOUBLE(41.0, st.anchorLat);
}

// The anchor comes from the MATCHED AT+CGNSSINFO answer: the AT+CGPSINFO probe in
// these fixtures deliberately reports a DIFFERENT (wrong) position, so an anchor
// built from the probe would be impossible to miss.
static void test_tracker_anchor_uses_the_matched_cgnss_position() {
  tracker::Config cfg = testCfg();
  tracker::Status st;
  const ScriptedSample pts[5] = {{0.0, 0.0, 1.0},
                                 {2.0, 1.0, 1.2},
                                 {-1.0, 2.0, 0.9},
                                 {1.0, -2.0, 1.4},
                                 {0.5, 0.5, 1.1}};
  // FIVE calls, ONE verified sample each: the anchor is assembled ACROSS calls and
  // a call that is still collecting must not spend itself on the SEND preparation
  // (no TLS provisioning, no web-root check) -- those would only delay the next
  // sample.
  tracker::Step last = tracker::Step::FixUnavailable;
  for (unsigned i = 0; i < 5; ++i) {
    ScriptedStream s;
    addAnchorCycleRules(s, &pts[i], 1, static_cast<int>(i),
                        /*decimalForm=*/false, /*cgnssOverride=*/nullptr,
                        /*sparePolls=*/0);
    last = runStep(s, cfg, st);
    if (i < 4) {
      TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)last);
      TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(i + 1), st.anchor.count);
      TEST_ASSERT_TRUE(s.tx().find("AT+CCERTLIST") == std::string::npos);
      TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
    }
  }
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)last);

  TEST_ASSERT_TRUE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(5u, st.anchor.count);
  TEST_ASSERT_EQUAL_UINT32(5u, st.anchorSamplesAccepted);
  TEST_ASSERT_EQUAL_UINT32(0u, st.anchorDuplicates);
  TEST_ASSERT_EQUAL_UINT32(0u, st.anchorUnmatched);
  TEST_ASSERT_EQUAL_STRING("ESTABLISHED", st.lastAnchorOutcome.c_str());
  TEST_ASSERT_TRUE(st.lastAnchorKept >= 3u);
  // The weighted mean of a tight cluster sits within a few metres of it.
  TEST_ASSERT_TRUE(trackpolicy::haversineMeters(
                       kBaseLat, kBaseLon, st.anchor.anchorLat,
                       st.anchor.anchorLon) < 5.0);
  // The probe's WRONG position (42 N / 30 E) was NEVER used.
  TEST_ASSERT_TRUE(st.anchor.anchorLat < 41.5);
  TEST_ASSERT_TRUE(st.anchor.anchorLon < 29.5);
}

// The DECIMAL-degree coordinate form must keep working end to end.
static void test_tracker_anchor_accepts_the_decimal_coordinate_form() {
  tracker::Config cfg = testCfg();
  tracker::Status st;
  const ScriptedSample pts[5] = {{0.0, 0.0, 1.0},  {1.0, 1.0, 1.0},
                                 {-1.0, 1.0, 1.0}, {1.0, -1.0, 1.0},
                                 {-1.0, -1.0, 1.0}};
  tracker::Step last = tracker::Step::FixUnavailable;
  for (unsigned i = 0; i < 5; ++i) {
    ScriptedStream s;
    addAnchorCycleRules(s, &pts[i], 1, static_cast<int>(i), /*decimalForm=*/true,
                        /*cgnssOverride=*/nullptr, /*sparePolls=*/0);
    last = runStep(s, cfg, st);
  }
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)last);
  TEST_ASSERT_TRUE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(5u, st.anchor.count);
  TEST_ASSERT_TRUE(trackpolicy::haversineMeters(
                       kBaseLat, kBaseLon, st.anchor.anchorLat,
                       st.anchor.anchorLon) < 5.0);
}

// The same GNSS time may NEVER be counted twice, so one fix cannot fake a
// cluster: with every poll reporting ONE time, no anchor is ever produced and
// nothing is sent -- and the repeats are counted, not hidden.
static void test_tracker_anchor_never_counts_the_same_gnss_time() {
  tracker::Config cfg = testCfg();
  tracker::Status st;
  const ScriptedSample pts[1] = {{0.0, 0.0, 1.0}};
  // NO spare distinct times: every answer of EVERY call carries the SAME time.
  ScriptedStream s1;
  addAnchorCycleRules(s1, pts, 1, /*startSecond=*/0, /*decimalForm=*/false,
                      /*cgnssOverride=*/nullptr, /*sparePolls=*/0);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)runStep(s1, cfg, st));
  TEST_ASSERT_FALSE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(1u, st.anchor.count);
  TEST_ASSERT_EQUAL_UINT32(1u, st.anchorSamplesAccepted);
  TEST_ASSERT_EQUAL_STRING("COLLECTING", st.lastAnchorOutcome.c_str());

  // The NEXT call measures that SAME GNSS time again and then runs out of its
  // bounded acquisition budget. Nothing new is stored, and NOTHING already held is
  // lost: the repeat is refused and COUNTED, and the cycle still sends nothing.
  ScriptedStream s2;
  addAnchorCycleRules(s2, pts, 1, /*startSecond=*/0, /*decimalForm=*/false,
                      /*cgnssOverride=*/nullptr, /*sparePolls=*/0);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)runStep(s2, cfg, st));
  TEST_ASSERT_FALSE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(1u, st.anchor.count);  // the held sample SURVIVED
  TEST_ASSERT_TRUE(st.anchorDuplicates > 0u);    // the repeat is counted
  TEST_ASSERT_EQUAL_UINT32(2u, st.anchorSamplesAccepted);
  TEST_ASSERT_EQUAL_UINT32(0u, st.attemptCount);
  TEST_ASSERT_EQUAL_UINT32(0u, st.successCount);
  TEST_ASSERT_EQUAL_STRING("COLLECTING", st.lastAnchorOutcome.c_str());
}

// A matched position whose GNSS TIME cannot be validated is REFUSED (it is never
// paired with another command's time) and reported as an unmatched sample.
static void test_tracker_anchor_refuses_an_unverifiable_time() {
  tracker::Config cfg = testCfg();
  tracker::Status st;
  const ScriptedSample pts[5] = {{0.0, 0.0, 1.0}, {1.0, 0.0, 1.0}, {2.0, 0.0, 1.0},
                                 {3.0, 0.0, 1.0}, {4.0, 0.0, 1.0}};
  // Position and quality are FINE in every answer, but the date/time is
  // IMPOSSIBLE (month 99, hour 99), so no sample may be used.
  ScriptedStream s;
  addAnchorCycleRules(
      s, pts, 5, /*startSecond=*/0, /*decimalForm=*/false,
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,991299,999999.0,50.0,0.0,0.0,"
      "1.5,1.0,1.2\r\nOK\r\n");
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)runStep(s, cfg, st));
  TEST_ASSERT_FALSE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(0u, st.anchor.count);
  TEST_ASSERT_TRUE(st.anchorUnmatched > 0u);
  TEST_ASSERT_EQUAL_UINT32(0u, st.attemptCount);
}

// A transient TLS failure in the very call that COMPLETES the anchor must not lose
// it: the anchor is final the moment its fifth distinct sample arrives, and the
// failure only postpones the send (the NEXT call retries the preparation).
static void test_tracker_anchor_completed_in_a_failing_cycle_is_kept() {
  tracker::Config cfg = testCfg();
  tracker::Status st;
  const ScriptedSample pts[5] = {{0.0, 0.0, 1.0},  {1.0, 0.0, 1.0},
                                 {-1.0, 0.0, 1.0}, {0.0, 1.0, 1.0},
                                 {0.0, -1.0, 1.0}};
  // Calls 1-4: four distinct samples, still collecting, nothing sent.
  for (unsigned i = 0; i < 4; ++i) {
    ScriptedStream si;
    addAnchorCycleRules(si, &pts[i], 1, static_cast<int>(i),
                        /*decimalForm=*/false, /*cgnssOverride=*/nullptr,
                        /*sparePolls=*/0);
    TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable,
                          (int)runStep(si, cfg, st));
  }
  TEST_ASSERT_FALSE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(4u, st.anchor.count);

  // Call 5: the fifth distinct sample arrives, but the TLS context can never be
  // verified (sslversion=0 / authmode=0) -> the call fails honestly AFTER the
  // anchor became final.
  ScriptedStream s5;
  s5.addRule("AT+CSSLCFG=2",
             "+CSSLCFG: 2,0,0,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  addAnchorCycleRules(s5, &pts[4], 1, /*startSecond=*/4, /*decimalForm=*/false,
                      /*cgnssOverride=*/nullptr, /*sparePolls=*/0);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::NotReady, (int)runStep(s5, cfg, st));

  // The failure is reported honestly, the anchor and its samples SURVIVED, and
  // nothing was sent.
  TEST_ASSERT_FALSE(st.contextVerified);
  TEST_ASSERT_TRUE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT8(5u, st.anchor.count);
  TEST_ASSERT_EQUAL_STRING("ESTABLISHED", st.lastAnchorOutcome.c_str());
  TEST_ASSERT_EQUAL_UINT32(0u, st.attemptCount);
  TEST_ASSERT_TRUE(s5.tx().find("AT+HTTPINIT") == std::string::npos);
}

// A matched answer whose OWN date/time is MISSING must not become an anchor
// sample: the AT+CGPSINFO time of the same cycle (VALID in this fixture) may not
// be substituted, because deduplication and freshness would then run over a
// DIFFERENT measurement's time.
static void test_tracker_anchor_refuses_a_missing_cgnss_time() {
  tracker::Config cfg = testCfg();
  tracker::Status st;
  const ScriptedSample pts[5] = {{0.0, 0.0, 1.0}, {1.0, 0.0, 1.0}, {2.0, 0.0, 1.0},
                                 {3.0, 0.0, 1.0}, {4.0, 0.0, 1.0}};
  // Position and quality are PERFECT every poll; the <date>,<utc> fields are EMPTY
  // while the AT+CGPSINFO probe of the same poll carries a VALID time -- exactly
  // the shape a silent fallback would accept.
  ScriptedStream s;
  addAnchorCycleRules(
      s, pts, 5, /*startSecond=*/0, /*decimalForm=*/false,
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,,,50.0,0.0,0.0,1.5,1.0,"
      "1.2\r\nOK\r\n");
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)runStep(s, cfg, st));
  TEST_ASSERT_FALSE(st.anchor.hasAnchor);
  TEST_ASSERT_EQUAL_UINT32(0u, st.anchorSamplesAccepted);  // NOTHING was counted
  TEST_ASSERT_EQUAL_UINT8(0u, st.anchor.count);
  TEST_ASSERT_TRUE(st.anchorUnmatched > 0u);               // the refusal is visible
  TEST_ASSERT_EQUAL_UINT32(0u, st.attemptCount);           // nothing was sent
}

static void test_tracker_quality_rejected_fix_is_not_anchored() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,42\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"25/01/01,00:00:00+00\"\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  // BAD quality (official STANDARD layout): mode=2 (2D) and HDOP=5.0 -> the
  // gate must REJECT this fix. Coordinates are SYNTHETIC.
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 2,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,10.0,0.0,0.0,1.5,5.0,1.2\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  g_stages.clear();
  tracker::Config cfg = testCfg();
  tracker::Status st;
  AtClient client(s, mockNow, mockDelay, testLimits());
  const tracker::Step r =
      tracker::step(client, mockNow, mockDelay, cfg, st, collectStage, &g_stages);

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::FixUnavailable, (int)r);
  TEST_ASSERT_FALSE(st.anchor.hasAnchor);  // no quality fix -> no anchor
  TEST_ASSERT_FALSE(st.hasSent);
  bool sawReject = false;
  for (size_t i = 0; i < g_stages.size(); ++i) {
    if (g_stages[i].find("quality rejected") != std::string::npos) {
      sawReject = true;
    }
  }
  TEST_ASSERT_TRUE(sawReject);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
}

// ===========================================================================
// Queue (pure): FIFO order, fixed capacity, explicit overflow loss policy.
// ===========================================================================
static void test_queue_is_fifo_and_bounded() {
  trackpolicy::TrackQueue q;
  TEST_ASSERT_EQUAL_UINT8(trackpolicy::kTrackQueueCapacity,
                          trackpolicy::kTrackQueueCapacity);
  trackpolicy::TrackPoint p;
  p.epoch = 1;
  TEST_ASSERT_TRUE(trackpolicy::queuePush(q, p));
  p.epoch = 2;
  TEST_ASSERT_TRUE(trackpolicy::queuePush(q, p));
  TEST_ASSERT_EQUAL_UINT8(2u, q.count);
  trackpolicy::TrackPoint out;
  TEST_ASSERT_TRUE(trackpolicy::queuePeek(q, out));
  TEST_ASSERT_EQUAL_UINT32(1u, out.epoch);  // OLDEST first (FIFO)
  TEST_ASSERT_TRUE(trackpolicy::queuePop(q, out));
  TEST_ASSERT_EQUAL_UINT32(1u, out.epoch);
  TEST_ASSERT_TRUE(trackpolicy::queuePeek(q, out));
  TEST_ASSERT_EQUAL_UINT32(2u, out.epoch);
  TEST_ASSERT_TRUE(trackpolicy::queuePop(q, out));
  TEST_ASSERT_FALSE(trackpolicy::queuePeek(q, out));  // empty
}

static void test_queue_overflow_drops_the_oldest_and_counts_it() {
  trackpolicy::TrackQueue q;
  trackpolicy::TrackPoint p;
  const uint16_t total = trackpolicy::kTrackQueueCapacity + 3u;
  for (uint16_t i = 0; i < total; ++i) {
    p.epoch = i;
    (void)trackpolicy::queuePush(q, p);
  }
  TEST_ASSERT_EQUAL_UINT8(trackpolicy::kTrackQueueCapacity, q.count);
  TEST_ASSERT_EQUAL_UINT32(3u, q.dropped);  // the explicit, countable loss
  trackpolicy::TrackPoint out;
  TEST_ASSERT_TRUE(trackpolicy::queuePeek(q, out));
  TEST_ASSERT_EQUAL_UINT32(3u, out.epoch);  // the OLDEST (0..2) was overwritten
}

// ===========================================================================
// Turn detection: a slow, noisy bearing is NEVER a turn.
// ===========================================================================
static void test_turn_requires_distance_speed_and_heading_change() {
  // Long, fast, sharply turning -> a turn.
  TEST_ASSERT_TRUE(trackpolicy::isTurn(50.0, 30.0, 20.0, 15.0, 3.0, 30.0));
  // Too short a step -> not a turn.
  TEST_ASSERT_FALSE(trackpolicy::isTurn(50.0, 10.0, 20.0, 15.0, 3.0, 30.0));
  // Too slow (parked noise): a big bearing swing from a nearly-still fix is NOT
  // a turn.
  TEST_ASSERT_FALSE(trackpolicy::isTurn(120.0, 30.0, 1.0, 15.0, 3.0, 30.0));
  // Heading change below the threshold -> not a turn.
  TEST_ASSERT_FALSE(trackpolicy::isTurn(20.0, 30.0, 20.0, 15.0, 3.0, 30.0));
}

// ===========================================================================
// RECORD SELECTION / production control (a measurement is NOT a record)
// ===========================================================================
static void test_record_budget_allows_one_per_interval_with_a_bounded_burst() {
  trackpolicy::RecordBudget b;
  b.intervalMs = 60000;
  b.burstCredits = 4;
  TEST_ASSERT_EQUAL_UINT8(4u, trackpolicy::refillRecordBudget(b, 0u));  // init
  for (int i = 0; i < 4; ++i) {
    TEST_ASSERT_TRUE(trackpolicy::takeRecordCredit(b));
  }
  // The bucket is empty: a fifth record in the SAME interval is refused, so the
  // production rate can never exceed one record per interval.
  TEST_ASSERT_FALSE(trackpolicy::takeRecordCredit(b));
  // One interval of MEASURED time grants exactly one credit.
  TEST_ASSERT_EQUAL_UINT8(1u, trackpolicy::refillRecordBudget(b, 60000u));
  TEST_ASSERT_TRUE(trackpolicy::takeRecordCredit(b));
  TEST_ASSERT_FALSE(trackpolicy::takeRecordCredit(b));
  // A long gap never grants more than the bounded burst.
  TEST_ASSERT_EQUAL_UINT8(4u, trackpolicy::refillRecordBudget(b, 600000u));

  // The refill REMAINDER is carried, so 20 s + 40 s == 60 s (no lost credit).
  trackpolicy::RecordBudget c;
  c.intervalMs = 60000;
  c.burstCredits = 4;
  (void)trackpolicy::refillRecordBudget(c, 0u);
  while (trackpolicy::takeRecordCredit(c)) {
  }
  TEST_ASSERT_EQUAL_UINT8(0u, trackpolicy::refillRecordBudget(c, 20000u));
  TEST_ASSERT_EQUAL_UINT8(1u, trackpolicy::refillRecordBudget(c, 40000u));

  // intervalMs == 0 disables production control (the old behaviour).
  trackpolicy::RecordBudget d;
  d.intervalMs = 0;
  d.burstCredits = 2;
  TEST_ASSERT_EQUAL_UINT8(2u, trackpolicy::refillRecordBudget(d, 0u));
}

static void test_record_budget_lowers_production_when_the_capacity_is_lower() {
  // The caller raises the interval to the MEASURED send duration: a 90 s send
  // capacity must NOT allow a 60 s production rate.
  trackpolicy::RecordBudget b;
  b.intervalMs = 90000;
  b.burstCredits = 4;
  (void)trackpolicy::refillRecordBudget(b, 0u);
  while (trackpolicy::takeRecordCredit(b)) {
  }
  TEST_ASSERT_EQUAL_UINT8(0u, trackpolicy::refillRecordBudget(b, 60000u));
  TEST_ASSERT_FALSE(trackpolicy::takeRecordCredit(b));
  // Only after the FULL measured capacity (90 s) is one record allowed again.
  TEST_ASSERT_EQUAL_UINT8(1u, trackpolicy::refillRecordBudget(b, 30000u));
  TEST_ASSERT_TRUE(trackpolicy::takeRecordCredit(b));
}

static void test_queue_overflow_reports_the_dropped_time_range() {
  trackpolicy::TrackQueue q;
  for (uint32_t i = 0; i < 60u; ++i) {
    trackpolicy::TrackPoint p;
    p.lat = 41.0 + 0.001 * static_cast<double>(i);
    p.lon = 29.0;
    p.epoch = 1000u + i;       // the MEASUREMENT time (GNSS UTC)
    p.filteredAnchor = false;  // MOVING route points
    (void)trackpolicy::queuePush(q, p);
  }
  TEST_ASSERT_EQUAL_UINT32(60u, q.pushed);
  TEST_ASSERT_EQUAL_UINT32(12u, q.dropped);  // 60 - capacity(48)
  TEST_ASSERT_EQUAL_UINT8(48u, q.count);
  // NOTHING is lost unaccounted for: produced = removed + held + dropped.
  TEST_ASSERT_EQUAL_UINT32(q.pushed, q.popped + q.count + q.dropped);
  // The OLDEST MOVING points were the ones dropped (the live route is kept) and
  // their measurement-time RANGE is retained, so a route gap is reported as an
  // INTERVAL, never as a silent hole.
  TEST_ASSERT_EQUAL_UINT32(1000u, q.firstDroppedEpoch);
  TEST_ASSERT_EQUAL_UINT32(1011u, q.lastDroppedEpoch);
  trackpolicy::TrackPoint head;
  TEST_ASSERT_TRUE(trackpolicy::queuePeek(q, head));
  TEST_ASSERT_EQUAL_UINT32(1012u, head.epoch);
}

// Point 6: a sustained, consistent GNSS displacement relocates the anchor, but it
// is NOT movement: `moving` stays false and MOVING-CONFIRMED is never emitted, so
// the residual uncertainty of the relocation decision stays visible.
static void test_relocation_stays_an_inference_never_movement() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  uint32_t t = 1002u;
  bool relocated = false;
  bool everConfirmed = false;
  bool everMoving = false;
  for (int i = 0; i < 40; ++i) {  // 80 s of a consistent ~30 m drift, 2 s apart
    const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
        mvOffset(41.0, 29.0, 30.0 + 0.2 * (i % 4), 0.1 * (i % 4), true, 4.0, t),
        th, st);
    relocated =
        relocated || (r.decision == trackpolicy::MovementDecision::RelocatedStationary);
    everConfirmed =
        everConfirmed || (r.decision == trackpolicy::MovementDecision::MovingConfirmed);
    everMoving = everMoving || st.moving;
    t += 2u;
  }
  TEST_ASSERT_TRUE(relocated);       // a sustained displacement IS inferred ...
  TEST_ASSERT_FALSE(everConfirmed);  // ... but it is never CONFIRMED movement
  TEST_ASSERT_FALSE(everMoving);
}

// ===========================================================================
// LOAD: production vs send capacity over 15 minutes of MOVEMENT, with a fast
// link, a SLOW link and a temporary outage. The accounting must balance at all
// times (pushed == popped + held + dropped) and a healthy link must never make
// the queue grow without bound.
// ===========================================================================
// ONE cycle for the load tests: TLS context and web root are already verified, so
// the cycle samples the GNSS and (when the send gate is open) drains ONE queued
// record. `actionDelayMs` > 0 delays the +HTTPACTION answer (a SLOW server).
void addLoadCycleRules(ScriptedStream& s, double eastM, double northM,
                       int secondOfDay, double speedKn, const char* actionLine,
                       uint32_t actionDelayMs = 0) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  if (actionLine != nullptr) {
    if (actionDelayMs == 0) {
      s.addRule("AT+HTTPACTION", actionLine);
    } else {
      // The command is ACKed AT ONCE ("OK") while the +HTTPACTION URC arrives
      // LATE (a slow server): exactly like the modem, only the URC is delayed, so
      // the bounded URC wait -- not the command timeout -- is what is exercised.
      s.addRule("AT+HTTPACTION", "OK\r\n", actionDelayMs, actionLine);
    }
  }
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("AT+CGPSINFO", cgpsProbeAt(secondOfDay, speedKn));
  s.addRule("AT+CGNSSINFO",
            cgnssMatchedAt(secondOfDay, eastM, northM, 1.0, false, speedKn));
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

// Same cycle, but with EXPLICIT AtClient limits (a slow link needs a longer
// silence tolerance before the bounded URC wait is allowed to give up).
tracker::Step runStepWithLimits(ScriptedStream& s, const tracker::Config& cfg,
                                tracker::Status& st, const at::Limits& limits) {
  AtClient client(s, mockNow, mockDelay, limits);
  return tracker::step(client, mockNow, mockDelay, cfg, st, nullptr, nullptr);
}

// A tolerance that lets a SLOW (seconds) +HTTPACTION answer arrive instead of
// treating the silence as "nothing more is coming".
at::Limits slowLinkLimits() {
  at::Limits limits = testLimits();
  limits.silenceMs = 100;
  limits.silenceMaxWaitMs = 10000;
  return limits;
}

// The `&timestamp=<epoch>` of the position request a cycle sent (0 = none sent).
uint32_t sentEpochOf(const ScriptedStream& s) {
  const std::string tx = s.tx();
  const std::string needle = "&timestamp=";
  const size_t at = tx.find(needle);
  if (at == std::string::npos) {
    return 0u;
  }
  uint32_t v = 0;
  for (size_t i = at + needle.size(); i < tx.size(); ++i) {
    const char c = tx[i];
    if (c < '0' || c > '9') {
      break;
    }
    v = v * 10u + static_cast<uint32_t>(c - '0');
  }
  return v;
}

// Drives `cycles` bounded cycles 5 s apart on the simulated clock along a straight
// NORTH track (25 m per 5 s = 18 km/h), continuing from cycle index `firstCycle`.
// The first `outageCycles` cycles answer the ingest request with HTTP status 0
// (the documented "failed before any HTTP response" case); the rest answer 200
// after `actionDelayMs`. Every SENT epoch is collected, so FIFO order and the
// accounting can be checked.
void driveLoad(tracker::Config& cfg, tracker::Status& st, int firstCycle,
               int cycles, double metresPerCycle, int outageCycles,
               uint32_t actionDelayMs, std::vector<uint32_t>* sentEpochs,
               const at::Limits* limits = nullptr) {
  const at::Limits lim = (limits != nullptr) ? *limits : testLimits();
  for (int k = 0; k < cycles; ++k) {
    const int i = firstCycle + k;
    // Model run()'s sleep-UNTIL-DUE behaviour: the next cycle starts exactly one
    // sampling interval after THIS cycle began, so the cycle's own work does not
    // inflate the sampled period (it would otherwise overstate the achieved gap).
    const uint32_t cycleStartMs = g_now;
    const int sod = 1 + ((i * 5) % 80000);
    const double northM = metresPerCycle * static_cast<double>(i);
    const char* action = (k < outageCycles)
                             ? "+HTTPACTION: 0,0,0\r\nOK\r\n"
                             : "+HTTPACTION: 0,200,42\r\nOK\r\n";
    ScriptedStream s;
    addLoadCycleRules(s, 0.0, northM, sod, 20.0, action, actionDelayMs);
    (void)runStepWithLimits(s, cfg, st, lim);
    const uint32_t sent = sentEpochOf(s);
    if (sent != 0u && sentEpochs != nullptr) {
      sentEpochs->push_back(sent);
    }
    // Sleep until the NEXT SAMPLE is due without moving the clock backwards (the
    // cycle's own work already advanced it): run() sleeps `interval - elapsed`
    // after the cycle, so the next cycle starts exactly one sampling interval
    // after the last sample -- never later, never earlier.
    const uint32_t dueMs = st.lastSampleMs + cfg.movingSampleIntervalMs;
    if (g_now < dueMs) {
      g_now = dueMs;
    }
  }
}

void seedLoadStatus(tracker::Status& st) {
  seedAnchor(st);
  // The readiness flow is CACHED (verified earlier in this boot), so every cycle
  // polls AT+CGPSINFO directly -- exactly what the load cycles script.
  st.gnssReadyCached = true;
  st.hasSampled = true;
  st.lastSampleMs = 0;
  st.contextVerified = true;
  st.clockReady = true;
  st.rootChecked = true;
  st.rootOk = true;
  st.haveReference = true;
  st.refEpoch = kFixEpoch;
  st.refMs = 0;
}

// ===========================================================================
// ROUTE RESOLUTION: the MOVING cadence target (5 s), a multi-turn route, the
// mode-split cadence and the SAME-ANSWER metric rule.
// ===========================================================================
// A +CGNSSINFO answer whose METRIC fields are EMPTY (no speed, no course): the
// parser must leave them INVALID, so nothing can be filled from another command.
std::string cgnssMatchedNoMetricsAt(int secondOfDay, double eastM, double northM,
                                    double hdop) {
  const double latDeg = kBaseLat + northM / 111320.0;
  const double lonDeg =
      kBaseLon + eastM / (111320.0 * std::cos(kBaseLat * kDegToRad));
  const double latWhole = std::floor(latDeg);
  const double lonWhole = std::floor(lonDeg);
  char latField[24];
  char lonField[24];
  std::snprintf(latField, sizeof(latField), "%09.4f",
                latWhole * 100.0 + (latDeg - latWhole) * 60.0);
  std::snprintf(lonField, sizeof(lonField), "%010.4f",
                lonWhole * 100.0 + (lonDeg - lonWhole) * 60.0);
  const std::string utcField = hhmmss(secondOfDay);
  char buf[224];
  std::snprintf(buf, sizeof(buf),
                "+CGNSSINFO: 3,12,4,2,%s,N,%s,E,010124,%s.0,50.0,,,1.5,"
                "%.2f,1.2\r\nOK\r\n",
                latField, lonField, utcField.c_str(), hdop);
  return std::string(buf);
}

// A cycle whose +CGPSINFO probe REPORTS a speed while the MATCHED +CGNSSINFO answer
// carries NO metric fields at all: the two must NEVER be mixed.
void addNoMetricCgnssCycleRules(ScriptedStream& s, double eastM, double northM,
                                int secondOfDay, const char* actionLine) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  if (actionLine != nullptr) {
    s.addRule("AT+HTTPACTION", actionLine);
  }
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("AT+CGPSINFO", cgpsProbeAt(secondOfDay, 20.0));  // 20 knots REPORTED
  s.addRule("AT+CGNSSINFO",
            cgnssMatchedNoMetricsAt(secondOfDay, eastM, northM, 1.0));
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

// A SERPENTINE route for the turn tests: `legCycles` cycles NORTH, then the same
// number EAST, then SOUTH, then WEST, repeating. Every switch is a real ~90 degree
// turn with 25 m legs at 18 km/h, and the cycle index of each switch is collected.
void driveTurnRoute(tracker::Config& cfg, tracker::Status& st, int cycles,
                    int legCycles, std::vector<uint32_t>* sentEpochs,
                    std::vector<int>* turnCycles) {
  const double de[4] = {0.0, 25.0, 0.0, -25.0};
  const double dn[4] = {25.0, 0.0, -25.0, 0.0};
  double east = 0.0;
  double north = 0.0;
  int leg = 0;
  for (int i = 0; i < cycles; ++i) {
    if (i > 0 && i % legCycles == 0) {
      leg = (leg + 1) % 4;
      if (turnCycles != nullptr) {
        turnCycles->push_back(i);
      }
    }
    if (i > 0) {
      east += de[leg];
      north += dn[leg];
    }
    const int sod = 1 + ((i * 5) % 80000);
    const uint32_t cycleStartMs = g_now;
    ScriptedStream s;
    addLoadCycleRules(s, east, north, sod, 20.0, "+HTTPACTION: 0,200,42\r\nOK\r\n");
    runStepWithLimits(s, cfg, st, testLimits());
    const uint32_t sent = sentEpochOf(s);
    if (sent != 0u && sentEpochs != nullptr) {
      sentEpochs->push_back(sent);
    }
    const uint32_t dueMs = st.lastSampleMs + cfg.movingSampleIntervalMs;
    if (g_now < dueMs) {
      g_now = dueMs;
    }
  }
}

static void test_load_15_min_moving_route_resolution_fast_http() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 5000;
  cfg.movingSampleIntervalMs = 5000;
  cfg.cadence.movingSendIntervalSec = 5;
  cfg.cadence.sendIntervalSec = 60;
  cfg.recordIntervalMovingMs = 5000;
  cfg.recordIntervalParkMs = 60000;
  tracker::Status st;
  seedLoadStatus(st);

  std::vector<uint32_t> sent;
  driveLoad(cfg, st, 0, 180, 25.0, 0, 0, &sent);  // 15 min x 5 s = 900 s

  TEST_ASSERT_TRUE(st.movement.moving);
  TEST_ASSERT_TRUE(st.samplesAccepted >= 150u);
  // THE ROUTE RESOLUTION, MEASURED: an accepted send and a record about every 5 s,
  // with NOTHING eliminated on a fast healthy link.
  TEST_ASSERT_TRUE(sent.size() >= 150u);
  TEST_ASSERT_EQUAL_UINT32(0u, st.recordsEliminated);
  TEST_ASSERT_EQUAL_UINT32(0u, st.turnPointsEliminated);
  TEST_ASSERT_TRUE(st.recordsSelected >= 150u);
  // The STEADY-STATE resolution is the 5 s target; the LONGEST gap covers the
  // route's warm-up (the anchor/candidate phase produces no record yet).
  TEST_ASSERT_TRUE(st.recordGapMs <= 6000u);
  TEST_ASSERT_TRUE(st.maxRecordGapMs <= 12000u);
  // The MOVING target is reported honestly: only the warm-up may miss it, and the
  // gate really used the 5 s interval (never the 60 s park cadence).
  // The gate used the MOVING target (5 s) -- or the SHORT backlog drain interval
  // while a backlog was being paged through; it NEVER fell back to the park cadence,
  // and the requested target itself was not changed.
  TEST_ASSERT_TRUE(st.lastEffectiveSendIntervalSec == 5u ||
                   st.lastEffectiveSendIntervalSec == 1u);
  TEST_ASSERT_TRUE(st.routeTargetMisses <= 2u);
  TEST_ASSERT_EQUAL((st.routeTargetMisses == 0u), st.routeTargetMet);
  // FIFO order, bounded queue, balanced accounting.
  for (size_t i = 1; i < sent.size(); ++i) {
    TEST_ASSERT_TRUE(sent[i] > sent[i - 1u]);
  }
  TEST_ASSERT_EQUAL_UINT32(0u, st.queue.dropped);
  TEST_ASSERT_TRUE(st.queue.count <= 4u);
  TEST_ASSERT_EQUAL_UINT32(st.queue.pushed,
                           st.queue.popped + st.queue.count + st.queue.dropped);
  // SAME-ANSWER speed: 20 knots reported by the MATCHED +CGNSSINFO answer is
  // 37.0 km/h (the documented knots->km/h conversion) -- not the raw 20, and not a
  // value taken from the +CGPSINFO probe.
  TEST_ASSERT_TRUE(st.lastMovementGnssKmh > 36.0 && st.lastMovementGnssKmh < 38.0);
}

static void test_load_multi_turn_route_preserves_turn_points() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 5000;
  cfg.movingSampleIntervalMs = 5000;
  tracker::Status st;
  seedLoadStatus(st);

  std::vector<uint32_t> sent;
  std::vector<int> turnCycles;
  driveTurnRoute(cfg, st, 180, 10, &sent, &turnCycles);

  TEST_ASSERT_TRUE(st.movement.moving);
  TEST_ASSERT_TRUE(st.turnRecords >= 10u);  // real turns were detected and kept
  TEST_ASSERT_EQUAL_UINT32(0u, st.turnPointsEliminated);
  TEST_ASSERT_EQUAL_UINT32(0u, st.recordsEliminated);
  // EVERY turn point reached the server: the measurement time of the turn sample
  // appears in the transmitted stream -- a PRESERVED turn, not a hole in the route.
  TEST_ASSERT_TRUE(turnCycles.size() >= 10u);
  for (size_t i = 0; i < turnCycles.size(); ++i) {
    const uint32_t epoch =
        kFixEpoch + 1u + static_cast<uint32_t>(turnCycles[i]) * 5u;
    bool found = false;
    for (size_t k = 0; k < sent.size(); ++k) {
      if (sent[k] == epoch) {
        found = true;
        break;
      }
    }
    TEST_ASSERT_TRUE(found);
  }
  // The route is still in ORDER, resolved to the moving cadence, and balanced.
  for (size_t i = 1; i < sent.size(); ++i) {
    TEST_ASSERT_TRUE(sent[i] > sent[i - 1u]);
  }
  TEST_ASSERT_TRUE(st.recordGapMs <= 6000u);
  TEST_ASSERT_TRUE(st.maxRecordGapMs <= 12000u);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queue.dropped);
  TEST_ASSERT_EQUAL_UINT32(st.queue.pushed,
                           st.queue.popped + st.queue.count + st.queue.dropped);
}

static void test_send_cadence_is_split_by_mode_and_drains_a_backlog() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 5000;
  cfg.movingSampleIntervalMs = 5000;
  tracker::Status st;
  seedLoadStatus(st);

  // PARKED: the slow heartbeat cadence.
  ScriptedStream s1;
  addLoadCycleRules(s1, 0.0, 0.0, 5, 0.0, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  g_now = 0;
  (void)runStep(s1, cfg, st);
  TEST_ASSERT_EQUAL_UINT32(60u, st.lastEffectiveSendIntervalSec);

  // MOVING: the ROUTE target (5 s), NOT the park cadence and NOT the 60 s floor.
  st.movement.moving = true;
  g_now += 10000u;
  ScriptedStream s2;
  addLoadCycleRules(s2, 0.0, 25.0, 15, 20.0, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  (void)runStep(s2, cfg, st);
  TEST_ASSERT_EQUAL_UINT32(5u, st.lastEffectiveSendIntervalSec);

  // A BACKLOG overrides BOTH: the short drain interval, so a recovered (or simply
  // fast) link is never throttled by the slow park cadence.
  trackpolicy::TrackPoint p;
  p.lat = 41.0;
  p.lon = 29.0;
  p.epoch = kFixEpoch + 60u;
  TEST_ASSERT_TRUE(trackpolicy::queuePush(st.queue, p));
  TEST_ASSERT_TRUE(trackpolicy::queuePush(st.queue, p));
  g_now += 10000u;
  ScriptedStream s3;
  addLoadCycleRules(s3, 0.0, 50.0, 25, 20.0, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  (void)runStep(s3, cfg, st);
  TEST_ASSERT_EQUAL_UINT32(1u, st.lastEffectiveSendIntervalSec);
}

static void test_speed_is_never_taken_from_a_different_command() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 5000;
  cfg.movingSampleIntervalMs = 5000;
  tracker::Status st;
  seedLoadStatus(st);

  // Cycle 1: no previous sample, so the derived fallback cannot speak either.
  ScriptedStream s1;
  addNoMetricCgnssCycleRules(s1, 0.0, 0.0, 5, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  g_now = 0;
  (void)runStep(s1, cfg, st);
  // +CGPSINFO REPORTED 20 knots, but the MATCHED answer carried NO speed: the fix
  // must report an INVALID speed -- the foreign value is NEVER substituted.
  TEST_ASSERT_TRUE(st.lastMovementGnssKmh < 0.0);

  // Three consistent 25 m / 5 s steps: movement is CONFIRMED by the
  // COORDINATE-DERIVED speed even though NO answer carried a <speed> field.
  for (int i = 1; i <= 4; ++i) {
    g_now += 5000u;
    ScriptedStream s;
    addNoMetricCgnssCycleRules(s, 0.0, 25.0 * i, 5 + i * 5,
                               "+HTTPACTION: 0,200,42\r\nOK\r\n");
    (void)runStep(s, cfg, st);
    TEST_ASSERT_TRUE(st.lastMovementGnssKmh < 0.0);  // still INVALID, always
  }
  TEST_ASSERT_TRUE(st.movement.moving);            // the derived speed confirmed it
  TEST_ASSERT_TRUE(st.lastMovementComputedKmh >= 0.0);
}

static void test_load_slow_http_reports_a_missed_route_target() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 5000;
  cfg.movingSampleIntervalMs = 5000;
  cfg.urcTimeoutMs = 30000;  // the DOCUMENTED URC wait (never shortened)
  cfg.cadence.movingSendIntervalSec = 5;
  cfg.recordIntervalMovingMs = 5000;
  tracker::Status st;
  seedLoadStatus(st);

  std::vector<uint32_t> sent;
  const at::Limits slow = slowLinkLimits();
  // A 7 s answer is SLOWER than the 5 s route target: the achieved resolution MUST
  // degrade visibly instead of the target being silently relaxed to 60 s.
  driveLoad(cfg, st, 0, 72, 25.0, 0, 7000u, &sent, &slow);

  TEST_ASSERT_TRUE(st.maxSendDurationMs >= 6000u);  // MEASURED, never assumed
  TEST_ASSERT_TRUE(sent.size() >= 4u);
  // Production drops to the MEASURED capacity: the 5 s target cannot be met, so the
  // record budget is throttled to what the transport actually delivered.
  TEST_ASSERT_TRUE(st.recordBudget.intervalMs >= 6000u);
  // ... and the failure of the target is REPORTED, not hidden.
  TEST_ASSERT_TRUE(st.routeTargetMisses > 0u);
  TEST_ASSERT_FALSE(st.routeTargetMet);
  TEST_ASSERT_TRUE(st.maxRecordGapMs >= 6000u);  // the achieved resolution
  // The REQUESTED target is unchanged (5 s), and a backlog switches the gate to the
  // short drain interval -- never silently to the 60 s park cadence.
  TEST_ASSERT_TRUE(st.lastEffectiveSendIntervalSec == 5u ||
                   st.lastEffectiveSendIntervalSec == 1u);
  // Production never exceeded capacity: the queue never overflowed (records that did
  // not fit are ELIMINATED and COUNTED, never silently dropped) and the accounting
  // balances.
  TEST_ASSERT_EQUAL_UINT32(0u, st.queue.dropped);
  TEST_ASSERT_TRUE(st.queue.count <= cfg.recordHighWaterMark);
  TEST_ASSERT_EQUAL_UINT32(st.queue.pushed,
                           st.queue.popped + st.queue.count + st.queue.dropped);
  // Sampling still ran; the send pause is bounded and MEASURED, never claimed absent.
  TEST_ASSERT_TRUE(st.samplesAccepted >= 40u);
  TEST_ASSERT_TRUE(st.maxSampleGapMs >= 6000u);
}

// A LATE answer (arriving after the bounded wait gave up) is a LOST-SYNC
// condition, never a silent success: nothing is sent, the record is PRESERVED,
// and the tracker stops honestly. This is the remaining single-UART limit, and it
// is why the wait is kept at its DOCUMENTED length instead of being shortened.
static void test_late_http_answer_is_a_bounded_honest_stop() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 5000;
  cfg.movingSampleIntervalMs = 5000;
  tracker::Status st;
  seedLoadStatus(st);

  ScriptedStream s;
  addLoadCycleRules(s, 0.0, 0.0, 5, 20.0, "+HTTPACTION: 0,200,42\r\nOK\r\n", 2000u);
  g_now = 0;
  const tracker::Step r = runStep(s, cfg, st);

  TEST_ASSERT_TRUE(r != tracker::Step::Sent);  // no false success
  TEST_ASSERT_EQUAL_UINT32(0u, st.successCount);
  TEST_ASSERT_TRUE(st.lastHttpStatus != 200);
  // NOTHING is lost: the record stays queued (peeked, never popped).
  TEST_ASSERT_EQUAL_UINT32(st.queue.pushed, st.queue.count);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queue.popped);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queue.dropped);
}

static void test_load_outage_then_recovery_drains_the_backlog_in_order() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 5000;
  cfg.movingSampleIntervalMs = 5000;
  cfg.recordIntervalParkMs = 60000;
  cfg.recordIntervalMovingMs = 5000;
  tracker::Status st;
  seedLoadStatus(st);

  driveLoad(cfg, st, 0, 72, 25.0, 72, 0, nullptr);  // 6 min: black-hole link
  // The ingest URL may still be TRANSMITTED (the transport cannot know the link is
  // dead), but NOTHING was ACCEPTED and nothing was deleted from the queue.
  TEST_ASSERT_EQUAL_UINT32(0u, st.successCount);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queue.popped);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queue.dropped);
  TEST_ASSERT_EQUAL_UINT32(st.queue.pushed, st.queue.count);  // all kept, none lost
  TEST_ASSERT_TRUE(st.httpFailures > 0u);
  TEST_ASSERT_TRUE(st.queue.count <= 12u);  // the budget kept production bounded
  const uint32_t backlog = st.queue.count;
  TEST_ASSERT_TRUE(backlog > 0u);
  trackpolicy::TrackPoint oldest;
  TEST_ASSERT_TRUE(trackpolicy::queuePeek(st.queue, oldest));

  std::vector<uint32_t> sentRecovery;
  driveLoad(cfg, st, 72, 60, 25.0, 0, 0, &sentRecovery);  // 5 min: link is back
  // The FIRST position sent after the link returned is the OLDEST queued record:
  // the backlog is drained IN ORDER (FIFO), never skipped or reordered, and it is
  // not replaced by the newer records either.
  TEST_ASSERT_TRUE(sentRecovery.size() > 0u);
  TEST_ASSERT_EQUAL_UINT32(oldest.epoch, sentRecovery[0]);
  for (size_t i = 1; i < sentRecovery.size(); ++i) {
    TEST_ASSERT_TRUE(sentRecovery[i] > sentRecovery[i - 1u]);
  }
  // The backlog is drained PROMPTLY: the BACKLOG gate (1 s), not the park cadence,
  // governs the drain, so the whole outage backlog is flushed and the queue returns
  // to a couple of records instead of being parked 60 s per record.
  TEST_ASSERT_TRUE(st.queue.popped >= backlog);
  // The queue is bounded by the high-water mark and PAGES the backlog through in
  // order (the oldest records go first) instead of growing.
  TEST_ASSERT_TRUE(st.queue.count <= cfg.recordHighWaterMark);
  // Accounting balances and nothing was dropped: the high-water mark keeps
  // production from burying the backlog, so the queue never overflows.
  TEST_ASSERT_EQUAL_UINT32(0u, st.queue.dropped);
  TEST_ASSERT_EQUAL_UINT32(st.queue.pushed,
                           st.queue.popped + st.queue.count + st.queue.dropped);
}

// ===========================================================================
// Short-displacement relocation: park NOISE vs a real SLOW carry (inside radius)
// ===========================================================================
static void test_displacement_cluster_relocates_a_short_carry() {
  trackpolicy::MovementThresholds th;  // defaults: radius 35 m, relocateMinM 25 m
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);

  // A real walk ~30 m east: THREE time-ordered, mutually CONSISTENT low-speed
  // samples. The first two only accumulate (still STATIONARY-ANCHORED); the third
  // completes the displaced cluster and RELOCATES the anchor.
  const trackpolicy::MovementResult r1 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 30.0, 0.0, false, 0.0, 1060u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                        (int)r1.decision);
  const trackpolicy::MovementResult r2 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 30.4, 0.1, false, 0.0, 1120u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                        (int)r2.decision);
  const trackpolicy::MovementResult r3 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 30.2, 0.1, false, 0.0, 1180u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::RelocatedStationary,
                        (int)r3.decision);
  TEST_ASSERT_TRUE(r3.reportAnchor);
  TEST_ASSERT_EQUAL_UINT8(3u, r3.historyCount);
  const double movedM = trackpolicy::haversineMeters(41.0, 29.0, st.anchorLat,
                                                     st.anchorLon);
  TEST_ASSERT_TRUE(movedM > 28.0 && movedM < 32.0);
}

static void test_displacement_ignores_park_noise_inside_the_radius() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);

  // The measured hardware drift sequence (8.3/13.5/24.8/12.1 m) plus isolated
  // jumps in DIFFERENT directions: park noise never forms a consistent, directed
  // cluster, so the anchor must stay put and no relocation may occur.
  const double east[7] = {8.3, 13.5, 24.8, 12.1, 31.3, 0.0, -30.0};
  const double north[7] = {0.0, 0.0, 0.0, 0.0, 0.0, 31.0, 0.0};
  uint32_t t = 1060u;
  for (int i = 0; i < 7; ++i) {
    const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
        mvOffset(41.0, 29.0, east[i], north[i], false, 0.0, t), th, st);
    t += 60u;
    TEST_ASSERT_FALSE(r.decision ==
                      trackpolicy::MovementDecision::RelocatedStationary);
  }
  TEST_ASSERT_EQUAL_DOUBLE(41.0, st.anchorLat);
  TEST_ASSERT_EQUAL_DOUBLE(29.0, st.anchorLon);
}

// A CONSISTENT but SHORT bias must NOT relocate. A systematic multipath pull of
// ~30 m in ONE direction across a few consecutive fixes (a few seconds at the
// device's 2 s sampling cadence) satisfies the distance, the cluster spread AND
// the direction test -- so the MEASURED-time floor is what refuses it. The GNSS
// course/bearing field is never consulted here (MovementFix carries no course).
static void test_displacement_rejects_a_short_consistent_bias() {
  trackpolicy::MovementThresholds th;  // defaults: 25 m / 20 m / 60 deg / 20 s
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);

  // Five consecutive fixes ~30 m east, 2 s apart: mutually consistent, all
  // beyond relocateMinM, SAME bearing -- and only 8 s of measured span.
  uint32_t t = 1002u;
  for (int i = 0; i < 5; ++i) {
    const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
        mvOffset(41.0, 29.0, 30.0 + 0.2 * i, 0.1 * i, false, 0.0, t), th, st);
    TEST_ASSERT_FALSE(r.decision ==
                      trackpolicy::MovementDecision::RelocatedStationary);
    t += 2u;
  }
  // The park anchor is untouched: the biased excursion never became a carry.
  TEST_ASSERT_EQUAL_DOUBLE(41.0, st.anchorLat);
  TEST_ASSERT_EQUAL_DOUBLE(29.0, st.anchorLon);

  // The bias ends and the receiver returns to the anchor: the displaced window
  // is cleared, so there is nothing left that could relocate later.
  const trackpolicy::MovementResult back = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 3.0, 0.0, false, 0.0, t), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                        (int)back.decision);
  TEST_ASSERT_EQUAL_DOUBLE(41.0, st.anchorLat);
  TEST_ASSERT_EQUAL_DOUBLE(29.0, st.anchorLon);

  // CONTROL (the proven false-relocation risk): with the measured-time floor
  // DISABLED, the very SAME consistent 2 s bias relocates the anchor after three
  // samples. That is the defect the floor removes -- so this test would fail
  // against the pre-fix rule, not merely differ from it.
  trackpolicy::MovementThresholds th0 = th;
  th0.relocateMinSpanSec = 0.0;
  trackpolicy::MovementState st0;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th0,
                                      st0);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 30.0, 0.0, false, 0.0, 1002u), th0, st0);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 30.2, 0.1, false, 0.0, 1004u), th0, st0);
  const trackpolicy::MovementResult r3 = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 30.4, 0.1, false, 0.0, 1006u), th0, st0);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::RelocatedStationary,
                        (int)r3.decision);
}

// The MEASURED-time floor must NOT disable the real ~30 m carry: a displaced
// cluster that is SUSTAINED for relocateMinSpanSec still relocates (and only
// then -- a fast sampling cadence must not be able to shorten the evidence).
static void test_displacement_relocates_a_sustained_carry() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);

  uint32_t t = 1002u;
  uint8_t relocations = 0;
  for (int i = 0; i < 12; ++i) {
    const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
        mvOffset(41.0, 29.0, 30.0 + 0.2 * (i % 3), 0.1 * (i % 3), false, 0.0, t),
        th, st);
    if (r.decision == trackpolicy::MovementDecision::RelocatedStationary) {
      ++relocations;
      break;
    }
    t += 2u;
  }
  TEST_ASSERT_EQUAL_UINT8(1u, relocations);
  // It relocated exactly when 20 s of measured span had accumulated (1002+20).
  TEST_ASSERT_EQUAL_UINT32(1022u, t);
  const double movedM =
      trackpolicy::haversineMeters(41.0, 29.0, st.anchorLat, st.anchorLon);
  TEST_ASSERT_TRUE(movedM > 28.0 && movedM < 32.0);
}

// The OUTSIDE-radius low-speed cluster obeys the same floor: a short run of
// consistent fixes beyond the radius is not a carried displacement either.
static void test_movement_outside_cluster_needs_a_sustained_displacement() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);

  // Four consistent low-speed fixes ~200 m away, 2 s apart (span 6 s).
  uint32_t t = 1002u;
  for (int i = 0; i < 4; ++i) {
    const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
        mvOffset(41.0, 29.0, -1.0 * i, 200.0 + 0.5 * i, false, 0.0, t), th, st);
    TEST_ASSERT_FALSE(r.decision ==
                      trackpolicy::MovementDecision::RelocatedStationary);
    t += 2u;
  }
  TEST_ASSERT_EQUAL_DOUBLE(41.0, st.anchorLat);
  TEST_ASSERT_EQUAL_DOUBLE(29.0, st.anchorLon);

  // The same cluster, now SUSTAINED past the 20 s floor, relocates again.
  bool relocated = false;
  for (int i = 0; i < 16 && !relocated; ++i) {
    const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
        mvOffset(41.0, 29.0, -1.0 * (i % 2), 200.0 + 0.5 * (i % 2), false, 0.0, t),
        th, st);
    relocated =
        (r.decision == trackpolicy::MovementDecision::RelocatedStationary);
    t += 2u;
  }
  TEST_ASSERT_TRUE(relocated);
  const double movedM =
      trackpolicy::haversineMeters(41.0, 29.0, st.anchorLat, st.anchorLon);
  TEST_ASSERT_TRUE(movedM > 195.0 && movedM < 205.0);
}

// Point 4: when the route ENDS, the park anchor becomes the LAST reliable
// position -- the ORIGINAL start point is never restored, so the map cannot jump
// back to the old parking slot after a ride.
static void test_movement_park_return_never_restores_the_start_anchor() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  // Three consistent 100 m north steps at 10 km/h confirm movement.
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 100.0, true, 10.0, 1000u), th, st);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 200.0, true, 10.0, 1060u), th, st);
  const trackpolicy::MovementResult rc = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 300.0, true, 10.0, 1120u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MovingConfirmed,
                        (int)rc.decision);
  TEST_ASSERT_EQUAL_UINT8(3u, rc.historyCount);  // the held candidates came back

  // Still moving at ~410 m, then two calm cycles -> moving exits.
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 410.0, true, 0.0, 1180u), th, st);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 412.0, true, 0.0, 1240u), th, st);
  const trackpolicy::MovementResult ce = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 413.0, true, 0.0, 1300u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::StationaryAnchored,
                        (int)ce.decision);
  TEST_ASSERT_FALSE(st.moving);
  const double fromStartM =
      trackpolicy::haversineMeters(41.0, 29.0, st.anchorLat, st.anchorLon);
  TEST_ASSERT_TRUE(fromStartM > 400.0);  // forward, never back to the start
  TEST_ASSERT_EQUAL_DOUBLE(41.0 + 410.0 / 111320.0, st.anchorLat);
}

static void test_movement_confirmation_releases_ordered_history() {
  trackpolicy::MovementThresholds th;
  trackpolicy::MovementState st;
  (void)trackpolicy::evaluateMovement(mvFix(41.0, 29.0, true, 0.0, 1000u), th, st);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 100.0, true, 10.0, 1000u), th, st);
  (void)trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 200.0, true, 10.0, 1060u), th, st);
  const trackpolicy::MovementResult r = trackpolicy::evaluateMovement(
      mvOffset(41.0, 29.0, 0.0, 300.0, true, 10.0, 1120u), th, st);
  TEST_ASSERT_EQUAL_INT((int)trackpolicy::MovementDecision::MovingConfirmed,
                        (int)r.decision);
  // The two earlier candidates are handed back IN ORDER so the route start is
  // recorded instead of lost.
  TEST_ASSERT_EQUAL_UINT8(3u, r.historyCount);
  TEST_ASSERT_EQUAL_UINT32(1000u, r.historyEpoch[0]);
  TEST_ASSERT_EQUAL_UINT32(1060u, r.historyEpoch[1]);
  TEST_ASSERT_EQUAL_UINT32(1120u, r.historyEpoch[2]);
  const double d01 = trackpolicy::haversineMeters(
      r.historyLat[0], r.historyLon[0], r.historyLat[1], r.historyLon[1]);
  TEST_ASSERT_TRUE(d01 > 90.0 && d01 < 110.0);
}

// ===========================================================================
// Tracker integration: queue survives an HTTP failure and is sent in ORDER.
// ===========================================================================
static void addOnePositionSendRules(ScriptedStream& s, const char* actionLine) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", actionLine);
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

static void test_tracker_queue_survives_http_failure_and_sends_in_order() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 3600000u;         // focus: no sampling in these steps
  cfg.movingSampleIntervalMs = 3600000u;
  tracker::Status st;
  seedAnchor(st);
  st.hasSampled = true;
  st.lastSampleMs = 0;
  st.contextVerified = true;               // TLS/root already verified
  st.clockReady = true;
  st.rootChecked = true;
  st.rootOk = true;
  st.haveReference = true;
  st.refEpoch = kFixEpoch;
  st.refMs = 0;

  trackpolicy::TrackPoint p1;
  p1.lat = 41.0;
  p1.lon = 29.0;
  p1.epoch = kFixEpoch;
  p1.filteredAnchor = true;
  trackpolicy::TrackPoint p2;
  p2.lat = 41.001;
  p2.lon = 29.0;
  p2.epoch = kFixEpoch + 100u;
  p2.filteredAnchor = true;
  TEST_ASSERT_TRUE(trackpolicy::queuePush(st.queue, p1));
  TEST_ASSERT_TRUE(trackpolicy::queuePush(st.queue, p2));

  // Step 1: the transport fails BEFORE an HTTP status (0) -> the record is KEPT.
  ScriptedStream s1;
  addOnePositionSendRules(s1, "+HTTPACTION: 0,0,0\r\nOK\r\n");
  g_now = 0;
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::BackoffWait, (int)runStep(s1, cfg, st));
  TEST_ASSERT_EQUAL_UINT8(2u, st.queue.count);   // NOTHING was deleted
  TEST_ASSERT_EQUAL_UINT32(0u, st.queueDropped);
  TEST_ASSERT_EQUAL_UINT32(1u, st.httpFailures);
  TEST_ASSERT_EQUAL_UINT32(1u, st.sendRetries);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queueSent);

  // Step 2: the next attempt is due and succeeds -> the OLDEST record goes first.
  g_now += 61000u;
  ScriptedStream s2;
  addOnePositionSendRules(s2, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s2, cfg, st));
  TEST_ASSERT_EQUAL_UINT8(1u, st.queue.count);   // exactly one record was sent
  TEST_ASSERT_EQUAL_UINT32(1u, st.queueSent);
  TEST_ASSERT_EQUAL_UINT32(1u, st.successCount);
  TEST_ASSERT_TRUE(s2.tx().find("timestamp=1704067200") != std::string::npos);
  TEST_ASSERT_TRUE(s2.tx().find("timestamp=1704067300") == std::string::npos);
}

// Only HTTP 200 is acceptance: a 4xx/5xx answer must NOT delete a queued record
// (the proven defect was popping on ANY 1xx-5xx status). A 200 is transport
// acceptance only -- a row in the Traccar database/map is separate evidence.
static void test_tracker_queue_keeps_the_record_on_a_non_200_answer() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 3600000u;
  cfg.movingSampleIntervalMs = 3600000u;
  tracker::Status st;
  seedAnchor(st);
  st.hasSampled = true;
  st.lastSampleMs = 0;
  st.contextVerified = true;
  st.clockReady = true;
  st.rootChecked = true;
  st.rootOk = true;
  st.haveReference = true;
  st.refEpoch = kFixEpoch;
  st.refMs = 0;

  trackpolicy::TrackPoint p1;
  p1.lat = 41.0;
  p1.lon = 29.0;
  p1.epoch = kFixEpoch;
  p1.filteredAnchor = true;
  TEST_ASSERT_TRUE(trackpolicy::queuePush(st.queue, p1));

  // HTTP 404: an error page is NOT an accepted position -> the record stays.
  ScriptedStream s1;
  addOnePositionSendRules(s1, "+HTTPACTION: 0,404,0\r\nOK\r\n");
  g_now = 0;
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::BackoffWait, (int)runStep(s1, cfg, st));
  TEST_ASSERT_EQUAL_UINT8(1u, st.queue.count);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queueSent);
  TEST_ASSERT_EQUAL_UINT32(0u, st.successCount);
  TEST_ASSERT_EQUAL_UINT32(1u, st.httpFailures);
  TEST_ASSERT_EQUAL_INT(404, st.lastHttpStatus);

  // HTTP 500 behaves the same way.
  g_now += 61000u;
  ScriptedStream s2;
  addOnePositionSendRules(s2, "+HTTPACTION: 0,500,0\r\nOK\r\n");
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::BackoffWait, (int)runStep(s2, cfg, st));
  TEST_ASSERT_EQUAL_UINT8(1u, st.queue.count);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queueSent);
  TEST_ASSERT_EQUAL_UINT32(2u, st.httpFailures);

  // HTTP 200 releases exactly that (still the OLDEST) record.
  g_now += 61000u;
  ScriptedStream s3;
  addOnePositionSendRules(s3, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s3, cfg, st));
  TEST_ASSERT_EQUAL_UINT8(0u, st.queue.count);
  TEST_ASSERT_EQUAL_UINT32(1u, st.queueSent);
  TEST_ASSERT_EQUAL_UINT32(1u, st.successCount);
  TEST_ASSERT_TRUE(s3.tx().find("timestamp=1704067200") != std::string::npos);
}

// A desync while sending must NOT lose the queued record.
static void test_tracker_queue_survives_a_desync() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 3600000u;
  cfg.movingSampleIntervalMs = 3600000u;
  tracker::Status st;
  seedAnchor(st);
  st.hasSampled = true;
  st.lastSampleMs = 0;
  st.contextVerified = true;
  st.rootChecked = true;
  st.haveReference = true;
  st.refEpoch = kFixEpoch;
  st.refMs = 0;

  trackpolicy::TrackPoint p1;
  p1.lat = 41.0;
  p1.lon = 29.0;
  p1.epoch = kFixEpoch;
  p1.filteredAnchor = true;
  TEST_ASSERT_TRUE(trackpolicy::queuePush(st.queue, p1));

  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "");  // no answer -> the AT channel desynchronises
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  g_now = 0;
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Desynced, (int)runStep(s, cfg, st));
  TEST_ASSERT_TRUE(st.desynced);
  TEST_ASSERT_EQUAL_UINT8(1u, st.queue.count);  // the record is still there
  TEST_ASSERT_EQUAL_UINT32(0u, st.queueDropped);
}

// ===========================================================================
// Readiness CACHE: verified once, then reused; a terminal ERROR invalidates it.
// ===========================================================================
static void test_tracker_readiness_cache_skips_the_flow_then_invalidates() {
  tracker::Config cfg = testCfg();
  cfg.gnssMaxWaitMs = 600000;  // long budget: the ERROR storm must stop it early
  tracker::Status st;
  seedAnchor(st);
  st.gnssReadyCached = true;  // this boot already verified the engine once
  st.hasSampled = true;
  st.lastSampleMs = 0;

  // The poll hits a TERMINAL ERROR while the cache says "ready": the cache is
  // invalidated and the full readiness flow will run again next time.
  ScriptedStream s;
  s.addRule("AT+CGPSINFO", "+CME ERROR: 3\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
  g_now = 0;
  const tracker::Step r = runStep(s, cfg, st);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::NotReady, (int)r);
  TEST_ASSERT_FALSE(st.desynced);
  TEST_ASSERT_TRUE(st.gnssErrorStorm);
  TEST_ASSERT_FALSE(st.gnssReadyCached);  // CACHE INVALIDATED
  // The readiness flow was NOT re-run this cycle (the cache was still valid at
  // the start): no power query was sent.
  TEST_ASSERT_TRUE(s.tx().find("AT+CGNSSPWR?") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);

  // Next attempt (cache cleared): the full readiness flow runs again and, with a
  // healthy engine, the sample is taken and sent.
  g_now += 100000u;
  st.contextVerified = true;  // TLS/root are out of scope for this test
  st.rootChecked = true;
  st.haveReference = true;
  st.refEpoch = kFixEpoch;
  st.refMs = g_now;
  ScriptedStream s2;
  s2.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s2.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s2.addRule("AT+CGNSSINFO", kCgnssQuality2024());
  addOnePositionSendRules(s2, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  const tracker::Step r2 = runStep(s2, cfg, st);
  TEST_ASSERT_TRUE(s2.tx().find("AT+CGNSSPWR?") != std::string::npos);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)r2);
  TEST_ASSERT_TRUE(st.gnssReadyCached);  // re-verified and cached again
}

// ===========================================================================
// Tracker integration: a real SHORT carry (inside the radius) relocates the
// park anchor on a few time-ordered, consistent quality samples.
// ===========================================================================
static void addSendCycleAt(ScriptedStream& s, double eastM, double northM,
                           int secondOfDay) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,42\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  addTlsProvisionRules(s);
  s.addRule("AT+CGPSINFO", cgpsProbeAt(secondOfDay));
  s.addRule("AT+CGNSSINFO", cgnssMatchedAt(secondOfDay, eastM, northM, 1.0));
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

static void test_tracker_short_carry_rebuilds_the_park_anchor() {
  tracker::Config cfg = testCfg();
  tracker::Status st;
  seedAnchor(st);
  st.gnssReadyCached = true;  // readiness out of scope: sample only
  st.hasSampled = true;
  st.lastSampleMs = 0;
  st.haveReference = true;
  st.refEpoch = kFixEpoch;
  st.refMs = 0;

  g_now = 0;
  ScriptedStream s1;
  addSendCycleAt(s1, 30.0, 0.0, 10);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s1, cfg, st));
  TEST_ASSERT_EQUAL_STRING("STATIONARY-ANCHORED", st.lastMovementDecision.c_str());

  g_now += 61000u;
  ScriptedStream s2;
  addSendCycleAt(s2, 30.4, 0.1, 70);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s2, cfg, st));
  TEST_ASSERT_EQUAL_STRING("STATIONARY-ANCHORED", st.lastMovementDecision.c_str());

  g_now += 61000u;
  ScriptedStream s3;
  addSendCycleAt(s3, 30.2, 0.1, 130);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s3, cfg, st));
  TEST_ASSERT_EQUAL_STRING("RELOCATED-STATIONARY", st.lastMovementDecision.c_str());
  const double movedM = trackpolicy::haversineMeters(41.0, 29.0, st.movement.anchorLat,
                                                     st.movement.anchorLon);
  TEST_ASSERT_TRUE(movedM > 28.0 && movedM < 32.0);
  // The park anchor is now the LAST stable cluster, never the old start point.
  TEST_ASSERT_TRUE(st.anchorFilteredRecords > 0u);
  // The relocation is an INFERENCE from clustered, direction-consistent samples --
  // NOT proof of motion. It is reported as such and it must never put the tracker
  // into moving mode (a sustained systematic bias looks exactly the same).
  TEST_ASSERT_TRUE(st.lastRelocationInferred);
  TEST_ASSERT_FALSE(st.movement.moving);
  TEST_ASSERT_TRUE(st.lastMovementDecision != std::string("MOVING"));
}

// The MEASURED route-resolution baseline (regression): on a healthy FAST link a
// 15-minute moving route resolves to the cadence target, nothing is eliminated and
// the target is reported as MET; a multi-turn route keeps EVERY turn point.
static void test_route_resolution_baseline_is_measured_and_reported() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 5000;
  cfg.movingSampleIntervalMs = 5000;
  cfg.cadence.movingSendIntervalSec = 5;
  cfg.recordIntervalMovingMs = 5000;
  tracker::Status st;
  seedLoadStatus(st);
  std::vector<uint32_t> sent;
  driveLoad(cfg, st, 0, 180, 25.0, 0, 0, &sent);
  // MEASURED: the STEADY-STATE resolution is the 5 s target (the current gap is
  // ~5.2 s here); the LONGEST gap covers the route's warm-up only.
  TEST_ASSERT_TRUE(st.recordGapMs <= 6000u);
  TEST_ASSERT_TRUE(st.maxRecordGapMs <= 12000u);
  TEST_ASSERT_TRUE(st.samplesAccepted >= 150u);
  TEST_ASSERT_TRUE(st.recordsSelected >= 150u);
  TEST_ASSERT_EQUAL_UINT32(0u, st.recordsEliminated);
  TEST_ASSERT_TRUE(st.routeTargetMet);
  TEST_ASSERT_EQUAL_UINT32(0u, st.routeTargetMisses);
  TEST_ASSERT_TRUE(st.maxSendDurationMs <= 1000u);  // a FAST link, MEASURED
  TEST_ASSERT_EQUAL_UINT32(st.queue.pushed,
                           st.queue.popped + st.queue.count + st.queue.dropped);

  // A multi-turn route keeps EVERY turn point: nothing is lost at a turn.
  tracker::Config cfg2 = testCfg();
  cfg2.sampleIntervalMs = 5000;
  cfg2.movingSampleIntervalMs = 5000;
  tracker::Status st2;
  seedLoadStatus(st2);
  std::vector<uint32_t> sent2;
  std::vector<int> turnCycles;
  driveTurnRoute(cfg2, st2, 180, 10, &sent2, &turnCycles);
  TEST_ASSERT_TRUE(st2.turnRecords >= 10u);
  TEST_ASSERT_EQUAL_UINT32(0u, st2.turnPointsEliminated);
  TEST_ASSERT_EQUAL_UINT32(0u, st2.recordsEliminated);
  TEST_ASSERT_TRUE(st2.recordGapMs <= 6000u);
  TEST_ASSERT_TRUE(st2.maxRecordGapMs <= 12000u);
}

// ===========================================================================
// UNATTENDED-TRACKING FIXES (proven defects from the 2026-10-13 outage):
//   * GNSS acquisition is SLICED so a fix-less search cannot starve a due send;
//   * queued records keep their OWN GNSS time and are refused when STALE;
//   * the data link (SIM/registration/attach/PDP) is recovered in bounded rounds
//     without a modem reset and without ever writing an APN;
//   * a desync is recovered with a bounded drain + VERIFIED handshake only, and
//     the readiness/TLS caches are re-verified instead of trusted;
//   * the persistent run record round-trips and is write-rate limited.
// ===========================================================================

// The data-link preconditions the bounded network round MEASURES. The APN value
// is a SYNTHETIC test string (no real APN is embedded in this project).
void addDataLinkReadyRules(ScriptedStream& s) {
  s.addRule("AT+CPIN?", "+CPIN: READY\r\nOK\r\n");
  s.addRule("AT+CREG?", "+CREG: 0,1\r\nOK\r\n");
  s.addRule("AT+CEREG?", "+CEREG: 0,1\r\nOK\r\n");
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGDCONT?",
            "+CGDCONT: 1,\"IP\",\"test.apn\",\"0.0.0.0\",0,0,0,0\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
}

// A GNSS engine that is READY but reports NO FIX, plus the whole send path.
void addNoFixSendRules(ScriptedStream& s, const char* actionLine) {
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO", "OK\r\n");
  addOnePositionSendRules(s, actionLine);
}

// Anchor + trusted reference + verified TLS/root (the state a running tracker is
// in) with ONE queued record carrying its OWN measurement time.
void seedOneQueuedRecord(tracker::Status& st, uint32_t epoch = kFixEpoch) {
  seedLoadStatus(st);
  trackpolicy::TrackPoint p;
  p.lat = 41.0;
  p.lon = 29.0;
  p.epoch = epoch;
  p.filteredAnchor = true;
  (void)trackpolicy::queuePush(st.queue, p);
}

// MEASURED DEFECT: with the whole acquisition inside ONE step(), a fix-less
// search (<= 600 s) also blocked every DUE queued record. The record must now be
// sent -- with its OWN GNSS time -- between two bounded slices.
static void test_due_record_is_sent_while_the_gnss_has_no_fix() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 2000u;        // a sample IS due this cycle
  cfg.movingSampleIntervalMs = 2000u;
  cfg.gnssMaxWaitMs = 600000u;   // the bounded attempt cap stays OPEN
  cfg.gnssSliceMs = 1000u;       // but only ONE short slice may run
  cfg.gnssSlicePauseMs = 5000u;
  tracker::Status st;
  seedOneQueuedRecord(st);

  g_now = 100000u;
  ScriptedStream s;
  addNoFixSendRules(s, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  const uint32_t before = g_now;
  const tracker::Step r = runStep(s, cfg, st);

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)r);
  TEST_ASSERT_EQUAL_UINT8(0u, st.queue.count);   // the record really was sent
  TEST_ASSERT_EQUAL_UINT32(1u, st.queueSent);
  TEST_ASSERT_TRUE(st.gnssNoFix >= 1u);           // the GNSS search DID run
  TEST_ASSERT_TRUE(st.gnssAttemptActive);         // and is still open
  TEST_ASSERT_EQUAL_UINT32(1u, st.gnssAttempts);  // no fresh attempt was needed
  // It was sent with its OWN measurement time, never re-stamped as a fresh fix.
  TEST_ASSERT_TRUE(s.tx().find("timestamp=1704067200") != std::string::npos);
  // And it was NOT delayed by the whole 600 s attempt.
  TEST_ASSERT_TRUE((g_now - before) < 10000u);
}

// The bounded attempt must still end HONESTLY: after the budget is spent the
// cycle reports FIX_UNAVAILABLE and the next cycle starts a FRESH attempt, while
// the slices in between stay short (never one 600 s block).
static void test_fixless_slices_are_bounded_and_close_the_attempt() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 1u;
  cfg.movingSampleIntervalMs = 1u;
  cfg.gnssMaxWaitMs = 600u;         // the attempt cap: a few short slices
  cfg.gnssSliceMs = 200u;
  cfg.gnssSlicePauseMs = 50u;
  tracker::Status st;
  seedLoadStatus(st);

  bool sawSearch = false;
  bool sawUnavailable = false;
  for (int i = 0; i < 6 && !sawUnavailable; ++i) {
    ScriptedStream s;
    s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
    s.addRule("AT+CGPSINFO", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n");
    s.addRule("AT+CGNSSINFO", "OK\r\n");
    s.addRule("ATE0", "OK\r\n");
    s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
    const uint32_t before = g_now;
    const tracker::Step r = runStep(s, cfg, st);
    // No cycle may ever consume the whole 600 s budget in one slice.
    TEST_ASSERT_TRUE((g_now - before) < 5000u);
    if (r == tracker::Step::FixSearch) {
      sawSearch = true;
      TEST_ASSERT_TRUE(st.gnssAttemptActive);  // the attempt is still open
    }
    if (r == tracker::Step::FixUnavailable) {
      sawUnavailable = true;
      TEST_ASSERT_FALSE(st.gnssAttemptActive);  // and it was closed honestly
      TEST_ASSERT_FALSE(st.desynced);
    }
  }
  TEST_ASSERT_TRUE(sawSearch);
  TEST_ASSERT_TRUE(sawUnavailable);
  // A handful of SHORT slices (never one long block), and exactly ONE bounded
  // attempt: the attempt is closed when its cap is spent.
  TEST_ASSERT_TRUE(st.gnssSlices >= 3u && st.gnssSlices <= 6u);
  TEST_ASSERT_EQUAL_UINT32(1u, st.gnssAttempts);
}

// Queue hygiene: a record that is no longer MEANINGFUL is refused (counted, with
// its measurement time) instead of being sent as if it were current.
static void test_stale_queued_record_is_refused_instead_of_sent() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 3600000u;  // focus: no sampling in this step
  cfg.movingSampleIntervalMs = 3600000u;
  cfg.maxQueuedAgeSec = 60u;        // only the last minute is still meaningful
  tracker::Status st;
  seedLoadStatus(st);

  trackpolicy::TrackPoint oldPoint;
  oldPoint.lat = 40.0;
  oldPoint.lon = 29.0;
  oldPoint.epoch = kFixEpoch - 1000u;   // ~17 minutes old -> STALE
  oldPoint.filteredAnchor = true;
  trackpolicy::TrackPoint freshPoint;
  freshPoint.lat = 41.0;
  freshPoint.lon = 29.0;
  freshPoint.epoch = kFixEpoch - 10u;   // 10 s old -> still meaningful
  freshPoint.filteredAnchor = true;
  (void)trackpolicy::queuePush(st.queue, oldPoint);
  (void)trackpolicy::queuePush(st.queue, freshPoint);

  g_now = 0;  // the projected UTC is exactly the reference epoch
  ScriptedStream s;
  addOnePositionSendRules(s, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  const tracker::Step r = runStep(s, cfg, st);

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)r);
  TEST_ASSERT_EQUAL_UINT32(1u, st.queueAged);     // the stale point was refused
  TEST_ASSERT_EQUAL_UINT8(0u, st.queue.count);
  TEST_ASSERT_EQUAL_UINT32(oldPoint.epoch, st.queue.firstAgedEpoch);
  // The refused measurement time NEVER reached the server...
  TEST_ASSERT_TRUE(s.tx().find("timestamp=1704066200") == std::string::npos);
  // ...while the still-meaningful one did.
  TEST_ASSERT_TRUE(s.tx().find("timestamp=1704067190") != std::string::npos);
}

// The network round separates SIM / registration / attach / PDP and RECOVERS the
// link with standard 3GPP commands: re-attach (AT+CGATT=1) and activation of the
// EXISTING context (AT+CGACT=1,<cid>). It never resets the modem and never writes
// an APN.
static void test_net_recovery_distinguishes_and_recovers_the_data_link() {
  ScriptedStream s;
  s.addRule("AT+CPIN?", "+CPIN: READY\r\nOK\r\n");
  s.addRule("AT+CREG?", "+CREG: 0,2\r\nOK\r\n");     // searching on the CS network
  s.addRule("AT+CEREG?", "+CEREG: 0,1\r\nOK\r\n");   // registered on EPS
  s.addRule("AT+CGATT?", "+CGATT: 0\r\nOK\r\n", 0, std::string(), false,
            /*once=*/true);
  s.addRule("AT+CGATT=1", "OK\r\n");
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");     // the confirming query
  s.addRule("AT+CGDCONT?",
            "+CGDCONT: 1,\"IP\",\"test.apn\",\"0.0.0.0\",0,0,0,0\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,0\r\nOK\r\n", 0, std::string(), false,
            /*once=*/true);
  s.addRule("AT+CGACT=1,1", "OK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");   // the confirming query
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  AtClient client(s, mockNow, mockDelay, testLimits());
  netrecovery::Plan p;
  p.commandTimeoutMs = 100;
  p.retries = 0;
  p.pauseMs = 10;
  p.maxRoundMs = 100000u;
  g_now = 0;
  const netrecovery::Result r = netrecovery::run(client, mockNow, mockDelay, p);

  TEST_ASSERT_TRUE(r.ready);
  TEST_ASSERT_EQUAL_INT((int)netrecovery::Outcome::Ready, (int)r.outcome);
  TEST_ASSERT_TRUE(r.simReady);
  TEST_ASSERT_TRUE(r.registered);
  TEST_ASSERT_TRUE(r.attached);
  TEST_ASSERT_TRUE(r.pdpActive);
  TEST_ASSERT_EQUAL_INT(1, r.cid);              // the EXISTING context was used
  TEST_ASSERT_EQUAL_UINT8(1, r.attachTries);
  TEST_ASSERT_EQUAL_UINT8(1, r.activateTries);
  TEST_ASSERT_EQUAL_UINT8(0, r.apnWrites);      // the APN was NEVER written
  TEST_ASSERT_FALSE(r.desynced);
  TEST_ASSERT_TRUE(s.tx().find("AT+CGDCONT=1") == std::string::npos);
  // No modem reset / power command was ever transmitted by the recovery.
  TEST_ASSERT_TRUE(s.tx().find("+CGNSSPWR") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("+CFUN") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("+CRESET") == std::string::npos);
}

// With NO context defined the round reports the blocker and writes NOTHING: an
// APN value must never be invented by the firmware.
static void test_net_recovery_reports_a_missing_context_without_writing_an_apn() {
  ScriptedStream s;
  s.addRule("AT+CPIN?", "+CPIN: READY\r\nOK\r\n");
  s.addRule("AT+CREG?", "+CREG: 0,1\r\nOK\r\n");
  s.addRule("AT+CEREG?", "+CEREG: 0,1\r\nOK\r\n");
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGDCONT?", "OK\r\n");   // no context at all
  s.addRule("AT+CGACT?", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  AtClient client(s, mockNow, mockDelay, testLimits());
  netrecovery::Plan p;
  p.commandTimeoutMs = 100;
  p.retries = 0;
  p.pauseMs = 10;
  p.maxRoundMs = 100000u;
  g_now = 0;
  const netrecovery::Result r = netrecovery::run(client, mockNow, mockDelay, p);

  TEST_ASSERT_FALSE(r.ready);
  TEST_ASSERT_EQUAL_INT((int)netrecovery::Outcome::NoPdpDefined, (int)r.outcome);
  TEST_ASSERT_EQUAL_INT((int)netrecovery::Stage::Pdp, (int)r.failedStage);
  TEST_ASSERT_EQUAL_UINT8(0, r.apnWrites);
  TEST_ASSERT_TRUE(s.tx().find("AT+CGDCONT=") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CGACT=") == std::string::npos);
  TEST_ASSERT_TRUE(r.reason.find("no PDP context") != std::string::npos);
}

// SIM and REGISTRATION are reported SEPARATELY and stop the round at that layer.
static void test_net_recovery_separates_sim_and_registration() {
  {
    // The SIM is present but NOT ready: the round stops at the SIM layer.
    ScriptedStream s;
    s.addRule("AT+CPIN?", "+CPIN: SIM PIN\r\nOK\r\n");
    AtClient client(s, mockNow, mockDelay, testLimits());
    netrecovery::Plan p;
    p.commandTimeoutMs = 100;
    p.retries = 0;
    g_now = 0;
    const netrecovery::Result r = netrecovery::run(client, mockNow, mockDelay, p);
    TEST_ASSERT_FALSE(r.ready);
    TEST_ASSERT_EQUAL_INT((int)netrecovery::Outcome::SimNotReady, (int)r.outcome);
    TEST_ASSERT_EQUAL_INT((int)netrecovery::Stage::Sim, (int)r.failedStage);
    TEST_ASSERT_FALSE(r.simReady);
    // Nothing beyond the SIM was queried: a later layer is not blamed.
    TEST_ASSERT_TRUE(s.tx().find("AT+CREG?") == std::string::npos);
    TEST_ASSERT_TRUE(s.tx().find("AT+CGATT") == std::string::npos);
  }
  {
    // Clear evidence of "not registered": reported as such, attach untouched.
    ScriptedStream s;
    s.addRule("AT+CPIN?", "+CPIN: READY\r\nOK\r\n");
    s.addRule("AT+CREG?", "+CREG: 0,0\r\nOK\r\n");
    s.addRule("AT+CEREG?", "+CEREG: 0,0\r\nOK\r\n");
    AtClient client(s, mockNow, mockDelay, testLimits());
    netrecovery::Plan p;
    p.commandTimeoutMs = 100;
    p.retries = 0;
    g_now = 0;
    const netrecovery::Result r = netrecovery::run(client, mockNow, mockDelay, p);
    TEST_ASSERT_FALSE(r.ready);
    TEST_ASSERT_EQUAL_INT((int)netrecovery::Outcome::NotRegistered,
                          (int)r.outcome);
    TEST_ASSERT_EQUAL_INT((int)netrecovery::Stage::Registration,
                          (int)r.failedStage);
    TEST_ASSERT_TRUE(r.registrationKnown);
    TEST_ASSERT_FALSE(r.registered);
    TEST_ASSERT_TRUE(s.tx().find("AT+CGATT") == std::string::npos);
  }
}

// A desync must NOT be a silent death: the channel is drained and re-proven with
// the fixed "AT" handshake, and the readiness/TLS caches are INVALIDATED so they
// are re-verified (the proof: the FULL readiness flow is queried again). No GPIO
// or power-cycle exists or is attempted.
static void test_desync_recovery_reverifies_caches_and_never_powers_off() {
  tracker::Config cfg = testCfg();
  cfg.desyncRecoveryRounds = 1;
  cfg.desyncRecoveryBackoffMs = 100u;
  tracker::Status st;
  seedLoadStatus(st);
  st.handshakeOk = true;
  st.contextVerified = true;
  st.gnssReadyCached = true;   // proven earlier in this "boot"

  ScriptedStream s;
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  AtClient client(s, mockNow, mockDelay, testLimits());
  client.begin();
  std::string resp;
  (void)client.send("AT+CGPSINFO", resp, 50, 0);   // no answer -> latch
  TEST_ASSERT_TRUE(client.desynchronized());
  g_now += 1000u;

  tracker::run(client, mockNow, mockDelay, cfg, st);

  TEST_ASSERT_EQUAL_UINT8(1u, st.desyncRecoveries);
  TEST_ASSERT_TRUE(st.desyncRecoveryExhausted);   // the blocker is REPORTED
  TEST_ASSERT_FALSE(st.contextVerified);          // the TLS cache was invalidated
  TEST_ASSERT_FALSE(st.netReady);
  // Proof that the READINESS cache was invalidated, not trusted: the full
  // readiness flow is queried again after the recovery.
  TEST_ASSERT_TRUE(s.tx().find("AT+CGNSSPWR?") != std::string::npos);
  // No power-cycle / reset command was ever transmitted.
  TEST_ASSERT_TRUE(s.tx().find("AT+CGNSSPWR=0") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CFUN=") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CRESET") == std::string::npos);
}

// If the link cannot be re-verified, EVERY bounded round is spent and then the
// tracker stops with the blocker stated -- never a blind retry, never a reset.
static void test_desync_recovery_is_bounded_and_reports_the_blocker() {
  tracker::Config cfg = testCfg();
  cfg.desyncRecoveryRounds = 2;
  cfg.desyncRecoveryBackoffMs = 100u;
  tracker::Status st;
  seedLoadStatus(st);

  ScriptedStream s;  // NOTHING is answered: the channel never comes back
  AtClient client(s, mockNow, mockDelay, testLimits());
  client.begin();
  std::string resp;
  (void)client.send("AT+CGPSINFO", resp, 50, 0);
  TEST_ASSERT_TRUE(client.desynchronized());
  g_now += 1000u;

  tracker::run(client, mockNow, mockDelay, cfg, st);

  TEST_ASSERT_EQUAL_UINT8(2u, st.desyncRecoveries);  // both bounded rounds
  TEST_ASSERT_TRUE(st.desyncRecoveryExhausted);
  TEST_ASSERT_TRUE(st.desynced);                    // the state is reported honestly
  TEST_ASSERT_TRUE(st.lastErrorClass == "AT_DESYNC");
  TEST_ASSERT_TRUE(st.lastReason.find("could not be re-verified") !=
                   std::string::npos);
  // Only the fixed "AT" probe was ever written to the latched channel.
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("+CGNSSPWR") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("+CFUN") == std::string::npos);
}

// A transport failure keeps the record AND drops the "link ready" verdict, so the
// next attempt verifies the data link again and the queued point finally lands.
static void test_http_failure_keeps_the_record_and_reverifies_the_link() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 3600000u;
  cfg.movingSampleIntervalMs = 3600000u;
  cfg.netRecoveryEnabled = true;   // the link IS verified as part of a send
  tracker::Status st;
  seedOneQueuedRecord(st);
  TEST_ASSERT_TRUE(st.contextVerified);

  // Cycle 1: the link verifies, the transport fails with NO HTTP status at all.
  g_now = 0;
  ScriptedStream s1;
  addDataLinkReadyRules(s1);
  addOnePositionSendRules(s1, "+HTTPACTION: 0,0,0\r\nOK\r\n");
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::BackoffWait, (int)runStep(s1, cfg, st));
  TEST_ASSERT_EQUAL_UINT8(1u, st.queue.count);   // the record is KEPT
  TEST_ASSERT_EQUAL_UINT32(0u, st.queueSent);
  TEST_ASSERT_EQUAL_UINT32(1u, st.httpFailures);
  TEST_ASSERT_FALSE(st.netReady);                // the verdict was DROPPED
  TEST_ASSERT_TRUE(st.lastErrorClass == "NETWORK");
  TEST_ASSERT_TRUE(s1.tx().find("AT+CPIN?") != std::string::npos);

  // Cycle 2: the link is verified AGAIN and the queued point is accepted.
  g_now += 61000u;
  ScriptedStream s2;
  addDataLinkReadyRules(s2);
  addOnePositionSendRules(s2, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s2, cfg, st));
  TEST_ASSERT_EQUAL_UINT8(0u, st.queue.count);
  TEST_ASSERT_EQUAL_UINT32(1u, st.successCount);
  TEST_ASSERT_TRUE(s2.tx().find("AT+CPIN?") != std::string::npos);  // re-verified
  TEST_ASSERT_TRUE(st.netReady);
  TEST_ASSERT_TRUE(st.lastErrorClass.empty());
  // The accepted send is stamped with the CURRENT projected UTC (61 s later).
  TEST_ASSERT_TRUE(st.lastHttpEpoch > kFixEpoch);
}

// The persistent record: a single short line, tolerant decode, and a write rate
// that only persists TRANSITIONS.
static void test_run_state_record_round_trips_and_is_write_limited() {
  runstate::Record r;
  r.bootCount = 7;
  r.lastResetReason = 4;
  r.lastGnssEpoch = 1704067200u;
  r.lastHttpEpoch = 1704067300u;
  r.lastHttpStatus = 200;
  r.lastError = runstate::ErrorClass::Network;
  std::snprintf(r.firmware, sizeof(r.firmware), "Oct 14 2026 13:20:11");

  const std::string enc = runstate::encode(r);
  TEST_ASSERT_TRUE(enc.size() <= runstate::kMaxEncodedLen);
  TEST_ASSERT_TRUE(enc.find('\n') == std::string::npos);
  TEST_ASSERT_TRUE(enc.find("err=NETWORK") != std::string::npos);

  runstate::Record back;
  TEST_ASSERT_TRUE(runstate::decode(enc, back));
  TEST_ASSERT_EQUAL_UINT32(7u, back.bootCount);
  TEST_ASSERT_EQUAL_INT(4, back.lastResetReason);
  TEST_ASSERT_EQUAL_UINT32(1704067200u, back.lastGnssEpoch);
  TEST_ASSERT_EQUAL_UINT32(1704067300u, back.lastHttpEpoch);
  TEST_ASSERT_EQUAL_INT(200, back.lastHttpStatus);
  TEST_ASSERT_EQUAL_INT((int)runstate::ErrorClass::Network, (int)back.lastError);
  TEST_ASSERT_TRUE(std::string(back.firmware) == "Oct 14 2026 13:20:11");

  // A corrupt/truncated record must never crash and never invent values.
  runstate::Record d;
  d.bootCount = 3;
  TEST_ASSERT_FALSE(runstate::decode("garbage;;err=;=5;", d));
  TEST_ASSERT_EQUAL_UINT32(3u, d.bootCount);
  TEST_ASSERT_EQUAL_INT((int)runstate::ErrorClass::None, (int)d.lastError);
  // ';' and '=' inside a value are sanitised, so the line stays parseable.
  TEST_ASSERT_TRUE(runstate::sanitizeField("a;b=c\n") == "a_b_c_");

  // ONLY a transition is written, and never faster than the minimum gap.
  TEST_ASSERT_FALSE(runstate::shouldWrite(1000u, 0u, false, 60000u));
  TEST_ASSERT_TRUE(runstate::shouldWrite(1000u, 0u, true, 60000u));
  TEST_ASSERT_FALSE(runstate::shouldWrite(2000u, 1000u, true, 60000u));
  TEST_ASSERT_TRUE(runstate::shouldWrite(61000u, 1000u, true, 60000u));
}

// The AGE clock must advance with the MONOTONIC time even when NO new fix arrives
// (the reference is only refreshed by a valid fix): otherwise the 6 h age limit
// would freeze and stale positions would be streamed forever. The records keep
// their OWN measurement time -- the projected clock is used ONLY for the age and
// the TLS/trusted-UTC checks.
static void test_queue_age_clock_advances_without_a_new_fix() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 2000u;
  cfg.movingSampleIntervalMs = 2000u;
  cfg.gnssMaxWaitMs = 400u;
  cfg.gnssSliceMs = 400u;
  cfg.maxQueuedAgeSec = 3600u;  // one hour
  tracker::Status st;
  seedOneQueuedRecord(st, kFixEpoch - 100u);  // 100 s old AT THE REFERENCE
  TEST_ASSERT_TRUE(st.haveReference);
  TEST_ASSERT_EQUAL_UINT32(kFixEpoch, st.refEpoch);

  // TWO HOURS pass with NO fix: only the monotonic clock advanced.
  g_now = 2u * 3600u * 1000u;
  ScriptedStream s1;
  addNoFixSendRules(s1, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  const tracker::Step r1 = runStep(s1, cfg, st);
  // The projected age (2 h + 100 s) exceeded the 1 h limit -> the record is REFUSED.
  // A FROZEN reference would have sent it instead.
  TEST_ASSERT_EQUAL_UINT32(1u, st.queueAged);
  TEST_ASSERT_EQUAL_UINT8(0u, st.queue.count);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queueSent);
  TEST_ASSERT_TRUE(s1.tx().find("AT+HTTPACTION") == std::string::npos);
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::NotDue, (int)r1);
  // The fix-less cycle did NOT touch the reference itself.
  TEST_ASSERT_EQUAL_UINT32(kFixEpoch, st.refEpoch);
  TEST_ASSERT_EQUAL_UINT32(0u, st.refMs);

  // A record that is NEW ENOUGH at the projected "now" is sent -- with its OWN
  // measurement time, never re-stamped by the projected clock.
  trackpolicy::TrackPoint fresh;
  fresh.lat = 41.0;
  fresh.lon = 29.0;
  fresh.epoch = kFixEpoch + 2u * 3600u - 50u;  // 50 s old at the projected now
  fresh.filteredAnchor = true;
  (void)trackpolicy::queuePush(st.queue, fresh);
  ScriptedStream s2;
  addNoFixSendRules(s2, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s2, cfg, st));
  TEST_ASSERT_TRUE(s2.tx().find("timestamp=1704074350") != std::string::npos);
  TEST_ASSERT_EQUAL_UINT32(kFixEpoch, st.refEpoch);  // still not refreshed
}

// After the bounded desync recovery the cached verdicts are INVALIDATED on
// purpose, but the TRUSTED UTC reference survives. TLS must therefore be
// re-verified -- and a due queued record sent -- with that reference, WITHOUT
// waiting for a new fix (the fix must not lock the queue again).
static void test_tls_is_reverified_after_a_desync_without_a_new_fix() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 2000u;
  cfg.movingSampleIntervalMs = 2000u;
  cfg.gnssMaxWaitMs = 400u;
  cfg.gnssSliceMs = 400u;
  cfg.maxQueuedAgeSec = 0u;
  tracker::Status st;
  seedOneQueuedRecord(st);
  // EXACTLY the state the desync recovery leaves behind: the channel is re-proven
  // (handshake ok) but every cached VERDICT was thrown away.
  st.contextVerified = false;
  st.rootChecked = false;
  st.gnssReadyCached = false;
  TEST_ASSERT_TRUE(st.haveReference);
  TEST_ASSERT_EQUAL_UINT32(kFixEpoch, st.refEpoch);

  g_now = 100000u;  // the reference is projected forward; NO fix is available
  ScriptedStream s;
  addNoFixSendRules(s, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  addTlsProvisionRules(s);
  const tracker::Step r = runStep(s, cfg, st);

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)r);  // NOT locked by the fix
  TEST_ASSERT_TRUE(st.contextVerified);                    // TLS was RE-verified
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"sslversion\",2,3") != std::string::npos);
  TEST_ASSERT_EQUAL_UINT8(0u, st.queue.count);
  // The record kept its OWN measurement time: the projected clock never rewrites it.
  TEST_ASSERT_TRUE(s.tx().find("timestamp=1704067200") != std::string::npos);
  TEST_ASSERT_EQUAL_UINT32(kFixEpoch, st.refEpoch);
}

// WITHOUT a trusted UTC reference the send path must NOT be relaxed: nothing is
// transmitted for the position and the blocker is named explicitly.
static void test_send_is_blocked_and_reported_without_a_trusted_utc() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 2000u;
  cfg.movingSampleIntervalMs = 2000u;
  cfg.gnssMaxWaitMs = 400u;
  cfg.gnssSliceMs = 400u;
  tracker::Status st;
  seedOneQueuedRecord(st);
  // A cold boot with NO fix yet: there is no trusted UTC at all.
  st.contextVerified = false;
  st.haveReference = false;
  st.refEpoch = 0;
  st.refMs = 0;
  st.lastFixEpoch = 0;

  g_now = 5000u;
  ScriptedStream s;
  addNoFixSendRules(s, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  const tracker::Step r = runStep(s, cfg, st);

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::NotReady, (int)r);
  TEST_ASSERT_FALSE(st.contextVerified);
  TEST_ASSERT_EQUAL_UINT8(1u, st.queue.count);  // the record is KEPT
  TEST_ASSERT_EQUAL_UINT32(0u, st.queueSent);
  // No position request was attempted at all without a trusted clock.
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPACTION") == std::string::npos);
  TEST_ASSERT_TRUE(st.lastReason.find("trusted UTC") != std::string::npos);
}

// The route must NOT regress: with slicing enabled the MOVING cadence and every
// turn point are still delivered (the same fixture the route tests use).
static void test_slicing_keeps_the_moving_cadence_and_turn_points() {
  tracker::Config cfg = testCfg();
  cfg.sampleIntervalMs = 5000;
  cfg.movingSampleIntervalMs = 5000;
  cfg.gnssMaxWaitMs = 600000u;
  cfg.gnssSliceMs = 1000u;  // slicing is ON for the whole route
  cfg.gnssSlicePauseMs = 5000u;
  tracker::Status st;
  seedLoadStatus(st);

  std::vector<uint32_t> sent;
  std::vector<int> turnCycles;
  g_now = 0;
  driveTurnRoute(cfg, st, 180, 10, &sent, &turnCycles);

  TEST_ASSERT_TRUE(st.movement.moving);
  TEST_ASSERT_TRUE(st.turnRecords >= 10u);          // turns are still recorded
  TEST_ASSERT_EQUAL_UINT32(0u, st.turnPointsEliminated);
  TEST_ASSERT_TRUE(sent.size() >= 100u);            // the route still flows
  TEST_ASSERT_TRUE(st.gnssSlices >= 150u);          // ONE bounded slice per cycle
  TEST_ASSERT_TRUE(st.gnssAttempts >= 1u);
  TEST_ASSERT_EQUAL_UINT32(0u, st.queue.dropped);
  // FIFO order is preserved.
  for (size_t i = 1; i < sent.size(); ++i) {
    TEST_ASSERT_TRUE(sent[i] > sent[i - 1u]);
  }
}

int main(int, char**) {
  UNITY_BEGIN();

  RUN_TEST(test_elapsed_and_projection_are_wraparound_safe);
  RUN_TEST(test_classify_fresh_stale_future_and_missing_time);
  RUN_TEST(test_send_gate_enforces_the_interval);
  RUN_TEST(test_backoff_increases_and_is_capped);
  RUN_TEST(test_tracker_boot_is_computer_free_and_sends_once);
  RUN_TEST(test_tracker_enforces_one_send_per_interval);
  RUN_TEST(test_tracker_desync_stops_without_sending);
  RUN_TEST(test_tracker_retries_after_fix_loss_and_re_acquires);
  RUN_TEST(test_tracker_gnss_budget_expiry_is_a_controlled_retry);
  RUN_TEST(test_tracker_resync_after_poll_timeout_keeps_tracking);
  RUN_TEST(test_tracker_resync_failure_stops_desynced_without_sending);
  RUN_TEST(test_gnss_never_starts_a_poll_with_a_truncated_timeout);
  RUN_TEST(test_gnss_no_fix_diagnostics_are_surfaced);
  RUN_TEST(test_gnss_malformed_diagnostics_are_coordinate_free);
  RUN_TEST(test_gnss_periodic_status_is_emitted_and_coordinate_free);
  RUN_TEST(test_gnss_readiness_diagnostics_are_surfaced);
  RUN_TEST(test_gnss_not_ready_skips_the_long_poll);
  RUN_TEST(test_gnss_ready_then_error_storm_stops_early);
  RUN_TEST(test_tracker_first_readiness_failure_uses_one_recovery);
  RUN_TEST(test_tracker_recovery_is_used_at_most_once_per_boot);
  RUN_TEST(test_recovery_budget_is_available_on_a_fresh_boot);
  RUN_TEST(test_recovery_power_cycle_is_off_confirm_then_on);
  RUN_TEST(test_recovery_desync_sends_no_power_command);
  RUN_TEST(test_recovery_then_quality_samples_build_the_anchor);
  RUN_TEST(test_movement_first_fix_anchors_and_reports);
  RUN_TEST(test_movement_kml_drift_pattern_stays_at_anchor);
  RUN_TEST(test_movement_high_speed_alone_never_moves_the_anchor);
  RUN_TEST(test_movement_three_valid_samples_confirm);
  RUN_TEST(test_movement_two_samples_do_not_confirm);
  RUN_TEST(test_movement_inconsistent_sample_restarts_the_run);
  RUN_TEST(test_movement_inside_return_clears_the_run);
  RUN_TEST(test_movement_invalid_speed_alone_is_not_movement);
  RUN_TEST(test_anchor_estimator_needs_five_distinct_times);
  RUN_TEST(test_anchor_estimator_never_counts_the_same_time_twice);
  RUN_TEST(test_anchor_estimator_drops_an_outlier_without_being_dragged);
  RUN_TEST(test_anchor_estimator_refuses_an_inconsistent_set);
  RUN_TEST(test_anchor_estimator_expires_a_stale_window);
  RUN_TEST(test_anchor_estimator_bounds_the_window_by_sample_times);
  RUN_TEST(test_anchor_estimator_caps_one_samples_weight);
  RUN_TEST(test_movement_three_clustered_low_speed_relocates);
  RUN_TEST(test_movement_moving_mode_exits_after_two_calm);
  RUN_TEST(test_movement_hardware_sequence_never_moves_anchor);
  RUN_TEST(test_movement_candidate_not_confirmed_by_a_single_high_speed);
  RUN_TEST(test_tracker_anchor_uses_the_matched_cgnss_position);
  RUN_TEST(test_tracker_anchor_accepts_the_decimal_coordinate_form);
  RUN_TEST(test_tracker_anchor_never_counts_the_same_gnss_time);
  RUN_TEST(test_tracker_anchor_refuses_an_unverifiable_time);
  RUN_TEST(test_tracker_anchor_refuses_a_missing_cgnss_time);
  RUN_TEST(test_tracker_anchor_completed_in_a_failing_cycle_is_kept);
  RUN_TEST(test_tracker_quality_rejected_fix_is_not_anchored);
  RUN_TEST(test_tracker_stationary_reports_anchor_with_new_timestamp);
  RUN_TEST(test_queue_is_fifo_and_bounded);
  RUN_TEST(test_queue_overflow_drops_the_oldest_and_counts_it);
  RUN_TEST(test_turn_requires_distance_speed_and_heading_change);
  RUN_TEST(test_displacement_cluster_relocates_a_short_carry);
  RUN_TEST(test_displacement_ignores_park_noise_inside_the_radius);
  RUN_TEST(test_displacement_rejects_a_short_consistent_bias);
  RUN_TEST(test_displacement_relocates_a_sustained_carry);
  RUN_TEST(test_movement_outside_cluster_needs_a_sustained_displacement);
  RUN_TEST(test_movement_park_return_never_restores_the_start_anchor);
  RUN_TEST(test_movement_confirmation_releases_ordered_history);
  RUN_TEST(test_tracker_queue_survives_http_failure_and_sends_in_order);
  RUN_TEST(test_tracker_queue_keeps_the_record_on_a_non_200_answer);
  RUN_TEST(test_tracker_queue_survives_a_desync);
  RUN_TEST(test_tracker_readiness_cache_skips_the_flow_then_invalidates);
  RUN_TEST(test_tracker_short_carry_rebuilds_the_park_anchor);
  RUN_TEST(test_record_budget_allows_one_per_interval_with_a_bounded_burst);
  RUN_TEST(test_record_budget_lowers_production_when_the_capacity_is_lower);
  RUN_TEST(test_queue_overflow_reports_the_dropped_time_range);
  RUN_TEST(test_relocation_stays_an_inference_never_movement);
  RUN_TEST(test_route_resolution_baseline_is_measured_and_reported);
  RUN_TEST(test_load_15_min_moving_route_resolution_fast_http);
  RUN_TEST(test_load_multi_turn_route_preserves_turn_points);
  RUN_TEST(test_send_cadence_is_split_by_mode_and_drains_a_backlog);
  RUN_TEST(test_speed_is_never_taken_from_a_different_command);
  RUN_TEST(test_load_slow_http_reports_a_missed_route_target);
  RUN_TEST(test_late_http_answer_is_a_bounded_honest_stop);
  RUN_TEST(test_load_outage_then_recovery_drains_the_backlog_in_order);
  RUN_TEST(test_due_record_is_sent_while_the_gnss_has_no_fix);
  RUN_TEST(test_fixless_slices_are_bounded_and_close_the_attempt);
  RUN_TEST(test_stale_queued_record_is_refused_instead_of_sent);
  RUN_TEST(test_net_recovery_distinguishes_and_recovers_the_data_link);
  RUN_TEST(test_net_recovery_reports_a_missing_context_without_writing_an_apn);
  RUN_TEST(test_net_recovery_separates_sim_and_registration);
  RUN_TEST(test_desync_recovery_reverifies_caches_and_never_powers_off);
  RUN_TEST(test_desync_recovery_is_bounded_and_reports_the_blocker);
  RUN_TEST(test_http_failure_keeps_the_record_and_reverifies_the_link);
  RUN_TEST(test_run_state_record_round_trips_and_is_write_limited);
  RUN_TEST(test_slicing_keeps_the_moving_cadence_and_turn_points);
  RUN_TEST(test_queue_age_clock_advances_without_a_new_fix);
  RUN_TEST(test_tls_is_reverified_after_a_desync_without_a_new_fix);
  RUN_TEST(test_send_is_blocked_and_reported_without_a_trusted_utc);

  return UNITY_END();
}
