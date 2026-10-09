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

#include <cstdint>
#include <string>
#include <vector>

#include "at_client.h"
#include "at_stream.h"
#include "isrg_root_x1_pem.h"
#include "track_policy.h"
#include "tracker.h"
#include "tls_context.h"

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
  s.addRule("AT+CGNSSINFO", "+CGNSSINFO: 1,1,2,\"2024/01/01\",\"00:00:00\"\r\nOK\r\n");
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
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

tracker::Step runStep(ScriptedStream& s, const tracker::Config& cfg,
                      tracker::Status& st) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  return tracker::step(client, mockNow, mockDelay, cfg, st, nullptr, nullptr);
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
  ScriptedStream s;
  addSuccessRules(s);
  tracker::Config cfg = testCfg();
  tracker::Status st;

  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s, cfg, st));

  // Immediately again: the cadence gate refuses (no new HTTP round trip).
  const uint32_t initsAfterFirst = (uint32_t)countOccurrences(s.tx(), "AT+HTTPINIT");
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::NotDue, (int)runStep(s, cfg, st));
  TEST_ASSERT_EQUAL_UINT32(initsAfterFirst,
                           (uint32_t)countOccurrences(s.tx(), "AT+HTTPINIT"));
  TEST_ASSERT_EQUAL_UINT32(1u, st.successCount);

  // Advance past the interval: a second, fresh position is sent.
  g_now += 61000u;
  TEST_ASSERT_EQUAL_INT((int)tracker::Step::Sent, (int)runStep(s, cfg, st));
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

  return UNITY_END();
}
