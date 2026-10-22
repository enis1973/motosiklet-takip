// ---------------------------------------------------------------------------
// Hardware-free tests for src/https_test.cpp.
//
// Run with:  pio test -e native
//
// A scripted in-memory stream plus a simulated clock drive the bounded HTTPS
// diagnostic without a modem. The tests encode the safety rules:
//   * only a FIXED url is requested; no device id and no coordinates appear in
//     ANY transmitted byte;
//   * the packet-data preconditions are READ-ONLY (no context is activated, no
//     HTTP command is sent when they are not met);
//   * every command and the +HTTPACTION URC wait are bounded;
//   * the HTTP service is cleaned up (AT+HTTPTERM) on the non-desync paths;
//   * after a lost-sync (desync) NOTHING further is transmitted;
//   * an HTTP status over https:// is reported as transport reachability only --
//     the module NEVER asserts that the certificate was verified.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cstdint>
#include <string>
#include <vector>

#include "at_client.h"
#include "at_stream.h"
#include "gnss_time.h"
#include "https_test.h"
#include "isrg_root_x1_pem.h"
#include "isrg_root_x2_pem.h"
#include "position_report.h"
#include "time_feed.h"
#include "tls_context.h"

namespace {

// --- Simulated time --------------------------------------------------------
uint32_t g_now = 0;
uint32_t mockNow() { return g_now; }
void mockDelay(uint32_t ms) { g_now += ms; }

// --- Scripted stream -------------------------------------------------------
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

  // Rules are matched IN ORDER on the transmitted command. `exact` matches the
  // whole command (needed for the bare "AT" handshake); otherwise a prefix of
  // the command is matched. Add the most specific tokens first.
  void addRule(const std::string& token,
               const std::string& response,
               uint32_t afterMs = 0,
               const std::string& afterText = std::string(),
               bool exact = false,
               bool once = false) {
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
    g_now += 1;  // time passes while bytes are shifted out
    fire();
    if (_pos >= _rx.size()) {
      return -1;
    }
    return static_cast<unsigned char>(_rx[_pos++]);
  }

  void write(const char* data, size_t len) override {
    _tx.append(data, len);
    const std::string chunk(data, len);
    for (size_t i = 0; i < _rules.size(); ++i) {
      const Rule r = _rules[i];
      const bool match =
          r.exact ? (chunk == r.token)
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
  limits.maxLineBytes = 128;
  limits.maxResponseBytes = 512;
  limits.silenceMs = 100;
  limits.silenceMaxWaitMs = 1000;
  limits.retryCap = 8;
  return limits;
}

httpstest::Plan testPlan() {
  httpstest::Plan plan;
  plan.url = "https://example.test/";  // a placeholder, never the real host
  plan.handshakeTimeoutMs = 300;
  plan.handshakeTries = 2;
  plan.commandTimeoutMs = 300;
  plan.urcTimeoutMs = 500;
  plan.retries = 1;
  return plan;
}

// A full set of well-behaved answers (attached + active context + HTTP 200).
void addCommonRules(ScriptedStream& s) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,42\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

void runAndCollect(ScriptedStream& s, httpstest::Result& out) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  const httpstest::Plan plan = testPlan();
  httpstest::run(client, plan, out, nullptr, nullptr);
}

void runPrecheck(ScriptedStream& s, httpstest::TlsPrecheck& out) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  const httpstest::Plan plan = testPlan();
  httpstest::runTlsPrecheck(client, plan, out, nullptr, nullptr);
}

tlsctx::Plan testTlsPlan() {
  tlsctx::Plan plan;
  plan.contextId = 1;
  plan.caFileName = "isrgrootx2.pem";
  plan.caPem = tlsctx::kIsrgRootX2Pem;
  plan.caPemLen = tlsctx::kIsrgRootX2PemLen;
  plan.handshakeTimeoutMs = 300;
  plan.handshakeTries = 2;
  plan.commandTimeoutMs = 300;
  plan.promptTimeoutMs = 300;
  plan.certDownTimeoutMs = 500;
  plan.retries = 1;
  return plan;
}

void runProvision(ScriptedStream& s, const tlsctx::Plan& plan,
                  tlsctx::Result& out) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  tlsctx::runProvision(client, plan, out, nullptr, nullptr);
}

// Well-behaved rules for a full provisioning run with an ALREADY usable clock.
void addProvisionRules(ScriptedStream& s) {
  s.addRule("AT+CCERTDOWN", ">\r\n");  // the documented '>' prompt
  s.addRule("-----BEGIN CERTIFICATE-----", "OK\r\n");  // result after the data
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");                // the five context writes
  s.addRule("AT+CSSLCFG=1",
            "+CSSLCFG: 1,3,1,0,300,\"isrgrootx2.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  // First list (before the download) is empty; after the download it lists the
  // file. Both are one-shot so the order is deterministic.
  s.addRule("AT+CCERTLIST", "OK\r\n", 0, std::string(), false, /*once=*/true);
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx2.pem\"\r\nOK\r\n", 0,
            std::string(), false, /*once=*/true);
  s.addRule("AT+CCLK?", "+CCLK: \"25/06/07,08:09:10+00\"\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

gnsstime::Plan testGnssPlan() {
  gnsstime::Plan p;
  p.maxWaitMs = 4000;
  p.pollIntervalMs = 100;
  p.readyWaitMs = 200;
  p.offConfirmWaitMs = 200;
  p.probeTimeoutMs = 300;
  p.commandTimeoutMs = 300;
  p.powerTimeoutMs = 300;
  p.retries = 1;
  return p;
}

void runGnssTime(ScriptedStream& s, const gnsstime::Plan& plan,
                 gnsstime::Result& out) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  gnsstime::run(client, mockNow, mockDelay, plan, out, nullptr, nullptr);
}

// A +CGPSINFO answer carrying a valid fix and a valid UTC date/time (010124 =
// 2024-01-01, 000000 = 00:00:00).
const char* kCgpsFixed2024() {
  return "+CGPSINFO: 4100.0000,N,02900.0000,E,010124,000000.0,10.0,0.0,0.0\r\nOK\r\n";
}

// A QUALITY +CGNSSINFO (official STANDARD layout): mode=3, GPS=12, GLO=4,
// BDO=2 -> 18 visible sats, PDOP=1.5 (<=4.0), HDOP=0.9 (<=2.5) -> passes the
// quality gate. Coordinates are SYNTHETIC.
const char* kCgnssQuality2024() {
  return "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,0.0,1.5,0.9,1.2\r\nOK\r\n";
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

// --- First real position report helpers -------------------------------------
posreport::Options testPosOptions() {
  posreport::Options o;
  o.rootUrl = "https://example.test/";
  o.baseUrl = "https://example.test/ingest";
  o.uniqueId = "tuareg660-01";
  o.sslCfgId = 2;
  o.nowEpochUtc = 0;  // freshness skipped unless a test sets it
  o.maxFixAgeSec = 900;
  o.handshakeTimeoutMs = 300;
  o.handshakeTries = 2;
  o.commandTimeoutMs = 300;
  o.urcTimeoutMs = 500;
  o.retries = 1;
  return o;
}

void addPositionRules(ScriptedStream& s, const char* actionResponse) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", actionResponse);
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
}

void runPosition(ScriptedStream& s, const posreport::Options& opt,
                 const gnsstime::FixSnapshot& fix, uint32_t epoch,
                 posreport::Result& out) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  posreport::run(client, opt, fix, epoch, out, nullptr, nullptr);
}

}  // namespace

void setUp(void) {
  g_now = 0;
  // The authorization barrier is process-wide by design; each test starts from
  // the state a fresh boot has (no header ever applied).
  httpstest::resetAuthorizationBarrierForTests();
}
void tearDown(void) {}

// ===========================================================================
// Happy path: status reachability vs. certificate verification are separate
// ===========================================================================
static void test_success_reports_status_and_never_claims_verification() {
  ScriptedStream s;
  addCommonRules(s);
  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_TRUE(out.ran);
  TEST_ASSERT_TRUE(out.handshakeOk);
  TEST_ASSERT_TRUE(out.attached);
  TEST_ASSERT_TRUE(out.contextActive);
  TEST_ASSERT_TRUE(out.httpInitOk);
  TEST_ASSERT_TRUE(out.urlSetOk);
  TEST_ASSERT_TRUE(out.actionAccepted);
  TEST_ASSERT_TRUE(out.parsed);
  TEST_ASSERT_EQUAL_INT(200, out.status);
  TEST_ASSERT_EQUAL_INT(42, out.datalen);
  TEST_ASSERT_EQUAL_INT((int)httpstest::Outcome::Pass, (int)out.tlsTransport);
  TEST_ASSERT_TRUE(out.termSent);
  TEST_ASSERT_TRUE(out.termOk);
  TEST_ASSERT_FALSE(out.desynced);

  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPPARA=\"URL\",\"https://example.test/\"") !=
                  std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPACTION=0") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPTERM") != std::string::npos);
}

static void test_no_device_id_or_coordinates_are_ever_transmitted() {
  ScriptedStream s;
  addCommonRules(s);
  httpstest::Result out;
  runAndCollect(s, out);

  // No device identifier and no position fields in ANY transmitted byte.
  TEST_ASSERT_TRUE(s.tx().find("tuareg") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("id=") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("lat=") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("lon=") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("gps") == std::string::npos);
}

static void test_urc_arriving_later_is_read_with_a_bounded_wait() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  // The +HTTPACTION URC is NOT in the action answer; it arrives 50 ms later.
  s.addRule("AT+HTTPACTION", "OK\r\n", 50, "+HTTPACTION: 0,200,7\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_TRUE(out.urcSeen);
  TEST_ASSERT_TRUE(out.parsed);
  TEST_ASSERT_EQUAL_INT(200, out.status);
  TEST_ASSERT_EQUAL_INT((int)httpstest::Outcome::Pass, (int)out.tlsTransport);
  TEST_ASSERT_TRUE(out.termOk);
}

// ===========================================================================
// Read-only preconditions gate the test
// ===========================================================================
static void test_not_attached_is_skip_and_sends_no_http_commands() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 0\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,0\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_EQUAL_INT((int)httpstest::Outcome::Skip, (int)out.tlsTransport);
  TEST_ASSERT_TRUE(s.tx().find("HTTPINIT") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPPARA") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPACTION") == std::string::npos);
}

static void test_no_active_context_is_skip_and_sends_no_http_commands() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,0\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_EQUAL_INT((int)httpstest::Outcome::Skip, (int)out.tlsTransport);
  TEST_ASSERT_TRUE(s.tx().find("HTTPINIT") == std::string::npos);
}

// ===========================================================================
// Result interpretation
// ===========================================================================
static void test_status_zero_is_a_tls_transport_failure() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,0,0\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_TRUE(out.parsed);
  TEST_ASSERT_EQUAL_INT(0, out.status);
  TEST_ASSERT_EQUAL_INT((int)httpstest::Outcome::Fail, (int)out.tlsTransport);
  TEST_ASSERT_TRUE(out.termOk);
}

// 710 and 715 are A76XX MODULE errors carried in the +HTTPACTION <statuscode>
// field (NOT HTTP statuses). They must be classified as the specific SSL
// failures -- never as an "unexpected HTTP status".
static void test_action_status_710_is_ssl_session_not_started() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,710,0\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_TRUE(out.parsed);
  TEST_ASSERT_EQUAL_INT(710, out.status);
  TEST_ASSERT_EQUAL_INT((int)httpstest::Outcome::Fail, (int)out.tlsTransport);
  TEST_ASSERT_TRUE(out.reason.find("710") != std::string::npos);
  TEST_ASSERT_TRUE(out.reason.find("SSL session") != std::string::npos);
  TEST_ASSERT_TRUE(out.reason.find("unexpected") == std::string::npos);
  TEST_ASSERT_TRUE(out.termOk);
}

static void test_action_status_715_is_a_tls_handshake_failure() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,715,0\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_TRUE(out.parsed);
  TEST_ASSERT_EQUAL_INT(715, out.status);
  TEST_ASSERT_EQUAL_INT((int)httpstest::Outcome::Fail, (int)out.tlsTransport);
  TEST_ASSERT_TRUE(out.reason.find("715") != std::string::npos);
  TEST_ASSERT_TRUE(out.reason.find("handshake") != std::string::npos);
  TEST_ASSERT_TRUE(out.reason.find("unexpected") == std::string::npos);
  TEST_ASSERT_TRUE(out.termOk);
}

static void test_urc_timeout_is_unknown_and_httpterm_is_still_sent() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "OK\r\n");  // no URC ever arrives
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_FALSE(out.parsed);
  TEST_ASSERT_EQUAL_INT((int)httpstest::Outcome::Unknown, (int)out.tlsTransport);
  TEST_ASSERT_TRUE(out.termSent);
  TEST_ASSERT_TRUE(out.termOk);
  // Bounded: the simulated clock never ran away.
  TEST_ASSERT_TRUE(g_now < 60000u);
}

static void test_httpaction_rejected_cleans_up_and_is_not_a_pass() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+CME ERROR: 3\r\n");  // terminal error, channel in sync
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_FALSE(out.actionAccepted);
  TEST_ASSERT_TRUE(out.tlsTransport != httpstest::Outcome::Pass);
  TEST_ASSERT_TRUE(out.termSent);  // HTTP was initialised, so it must be released
}

// ===========================================================================
// Desync: nothing may be sent after a lost-sync latch
// ===========================================================================
static void test_desync_at_init_sends_nothing_afterwards() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  // No rule for AT+HTTPINIT: it times out and latches a desync.
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_TRUE(out.desynced);
  TEST_ASSERT_TRUE(out.tlsTransport != httpstest::Outcome::Pass);
  // Nothing after the lost-sync latch: no URL, no action, no term.
  TEST_ASSERT_TRUE(s.tx().find("HTTPPARA") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPACTION") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPTERM") == std::string::npos);
}

static void test_desync_before_precheck_sends_no_http_or_packet_commands() {
  ScriptedStream s;  // nothing ever answers, not even "AT" -> handshake desync
  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_FALSE(out.handshakeOk);
  TEST_ASSERT_TRUE(out.desynced);
  TEST_ASSERT_TRUE(s.tx().find("CGATT") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPINIT") == std::string::npos);
}

static void test_httpterm_confirmed_on_the_happy_path_only_once() {
  ScriptedStream s;
  addCommonRules(s);
  httpstest::Result out;
  runAndCollect(s, out);

  TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)countOccurrences(s.tx(), "AT+HTTPTERM"));
  TEST_ASSERT_TRUE(out.termOk);
}

// ===========================================================================
// READ-ONLY TLS precheck (AT+CSSLCFG=0 / AT+CCLK? / AT+CCERTLIST)
// ===========================================================================
static void test_tls_precheck_reads_only_and_sends_no_https_request() {
  ScriptedStream s;
  s.addRule("AT+CSSLCFG=0",
            "+CSSLCFG: 0,4,0,1,300,\"\",\"\",\"\",\"\",0\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"25/01/02,03:04:05+12\"\r\nOK\r\n");
  s.addRule("AT+CCERTLIST", "OK\r\n");  // no certificate stored
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::TlsPrecheck out;
  runPrecheck(s, out);

  TEST_ASSERT_TRUE(out.ran);
  TEST_ASSERT_TRUE(out.handshakeOk);
  TEST_ASSERT_TRUE(out.sslcfgRead);
  TEST_ASSERT_TRUE(out.sslcfgParsed);
  TEST_ASSERT_EQUAL_INT(0, out.contextIndex);
  TEST_ASSERT_EQUAL_INT(4, out.sslversion);       // 4 = "All"
  TEST_ASSERT_EQUAL_INT(0, out.authmode);         // 0 = no verification
  TEST_ASSERT_EQUAL_INT(1, out.ignorelocaltime);
  TEST_ASSERT_EQUAL_INT(300, out.negotiatetime);
  TEST_ASSERT_FALSE(out.caAssigned);
  TEST_ASSERT_EQUAL_INT(0, out.enableSni);
  TEST_ASSERT_TRUE(out.clockRead);
  TEST_ASSERT_TRUE(out.clockParsed);
  TEST_ASSERT_TRUE(out.clock == "25/01/02,03:04:05+12");
  TEST_ASSERT_FALSE(out.clockLooksUnset);
  TEST_ASSERT_TRUE(out.certListRead);
  TEST_ASSERT_EQUAL_INT(0, (int)out.certCount);
  TEST_ASSERT_FALSE(out.desynced);
  // authmode 0 must be reported as "no verification", never as OK.
  TEST_ASSERT_TRUE(out.reason.find("authmode 0") != std::string::npos);

  // Exactly the three documented READ commands were transmitted.
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=0") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCLK?") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTLIST") != std::string::npos);
  TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)countOccurrences(s.tx(), "AT+CSSLCFG"));

  // NO write command and NO HTTPS request (no URL is ever sent).
  TEST_ASSERT_TRUE(s.tx().find("AT+CCLK=") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDOWN") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDELE") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTMOVE") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPINIT") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPPARA") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPACTION") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=0,") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("https://") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("motosiklet-takip") == std::string::npos);
}

static void test_tls_precheck_reports_authmode_needing_a_ca() {
  ScriptedStream s;
  // authmode 1 (server/root CA) but NO CA file assigned.
  s.addRule("AT+CSSLCFG=0",
            "+CSSLCFG: 0,4,1,1,300,\"\",\"\",\"\",\"\",0\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"25/06/07,08:09:10-05\"\r\nOK\r\n");
  s.addRule("AT+CCERTLIST", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::TlsPrecheck out;
  runPrecheck(s, out);

  TEST_ASSERT_TRUE(out.sslcfgParsed);
  TEST_ASSERT_EQUAL_INT(1, out.authmode);
  TEST_ASSERT_FALSE(out.caAssigned);
  // The report must flag the missing CA, not hide it.
  TEST_ASSERT_TRUE(out.reason.find("CA") != std::string::npos);
}

static void test_tls_precheck_parses_ca_sni_and_lists_certificates() {
  ScriptedStream s;
  s.addRule("AT+CSSLCFG=0",
            "+CSSLCFG: 0,3,1,0,120,\"ca.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"80/01/01,00:00:00+00\"\r\nOK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"ca.pem\"\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::TlsPrecheck out;
  runPrecheck(s, out);

  TEST_ASSERT_TRUE(out.sslcfgParsed);
  TEST_ASSERT_EQUAL_INT(3, out.sslversion);   // TLS1.2 only
  TEST_ASSERT_EQUAL_INT(1, out.authmode);     // server (root CA)
  TEST_ASSERT_EQUAL_INT(0, out.ignorelocaltime);
  TEST_ASSERT_EQUAL_INT(120, out.negotiatetime);
  TEST_ASSERT_TRUE(out.caAssigned);
  TEST_ASSERT_TRUE(out.caFile == "ca.pem");   // a FILE NAME, never an index
  TEST_ASSERT_EQUAL_INT(1, out.enableSni);    // SNI on
  TEST_ASSERT_TRUE(out.clockParsed);
  TEST_ASSERT_TRUE(out.clockLooksUnset);      // year 80 / 00:00:00 -> heuristic
  TEST_ASSERT_TRUE(out.certListRead);
  TEST_ASSERT_EQUAL_INT(1, (int)out.certCount);
  TEST_ASSERT_TRUE(out.certListWellFormed);
}

static void test_tls_precheck_desync_sends_nothing_afterwards() {
  ScriptedStream s;
  // No rule for AT+CSSLCFG=0: it times out and latches a desync.
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  httpstest::TlsPrecheck out;
  runPrecheck(s, out);

  TEST_ASSERT_TRUE(out.desynced);
  TEST_ASSERT_FALSE(out.sslcfgRead);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=0") != std::string::npos);
  // Nothing after the lost-sync latch.
  TEST_ASSERT_TRUE(s.tx().find("AT+CCLK") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTLIST") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPINIT") == std::string::npos);
}

// ===========================================================================
// Certificate-verified provisioning (TLS context 1)
// ===========================================================================
static void test_ca_pem_is_the_real_isrg_root_x2() {
  TEST_ASSERT_EQUAL_UINT32(790u, (uint32_t)tlsctx::kIsrgRootX2PemLen);
  const std::string pem(tlsctx::kIsrgRootX2Pem, tlsctx::kIsrgRootX2PemLen);
  const std::string endMarker = "-----END CERTIFICATE-----\n";
  TEST_ASSERT_TRUE(pem.rfind("-----BEGIN CERTIFICATE-----\n", 0) == 0);
  TEST_ASSERT_TRUE(pem.size() >= endMarker.size() &&
                   pem.compare(pem.size() - endMarker.size(), endMarker.size(),
                               endMarker) == 0);
}

static void test_ca_pem_is_the_real_isrg_root_x1() {
  // ISRG Root X1 (the RSA root of the comparison target) from the OFFICIAL
  // source; 1939 bytes, LF line endings, trailing newline preserved.
  TEST_ASSERT_EQUAL_UINT32(1939u, (uint32_t)tlsctx::kIsrgRootX1PemLen);
  const std::string pem(tlsctx::kIsrgRootX1Pem, tlsctx::kIsrgRootX1PemLen);
  const std::string endMarker = "-----END CERTIFICATE-----\n";
  TEST_ASSERT_TRUE(pem.rfind("-----BEGIN CERTIFICATE-----\n", 0) == 0);
  TEST_ASSERT_TRUE(pem.size() >= endMarker.size() &&
                   pem.compare(pem.size() - endMarker.size(), endMarker.size(),
                               endMarker) == 0);
  // X1's first base64 line ("MIIFaz...") must be present right after the header.
  TEST_ASSERT_TRUE(pem.find("\nMIIFaz") != std::string::npos);
  // X1 and X2 are DIFFERENT certificates (different lengths and bytes).
  TEST_ASSERT_TRUE(tlsctx::kIsrgRootX1PemLen != tlsctx::kIsrgRootX2PemLen);
  const std::string x2(tlsctx::kIsrgRootX2Pem, tlsctx::kIsrgRootX2PemLen);
  TEST_ASSERT_TRUE(pem != x2);
}

static void test_cclk_format_and_usability() {
  std::string s;
  TEST_ASSERT_FALSE(tlsctx::formatCclk(0, s));          // unknown -> refuse
  TEST_ASSERT_TRUE(tlsctx::formatCclk(1704067200u, s)); // 2024-01-01T00:00:00Z
  TEST_ASSERT_TRUE(s == "24/01/01,00:00:00+00");

  TEST_ASSERT_TRUE(tlsctx::clockUsable("25/06/07,08:09:10+00"));
  TEST_ASSERT_FALSE(tlsctx::clockUsable("80/01/01,00:00:00+00"));  // SIMCom default
  TEST_ASSERT_FALSE(tlsctx::clockUsable("70/01/01,00:53:40+00"));  // unset
  TEST_ASSERT_FALSE(tlsctx::clockUsable("25/13/01,00:00:00+00"));  // month
  TEST_ASSERT_FALSE(tlsctx::clockUsable("25/01/32,00:00:00+00"));  // day
  TEST_ASSERT_FALSE(tlsctx::clockUsable("25/01/01,24:00:00+00"));  // hour
  TEST_ASSERT_FALSE(tlsctx::clockUsable("garbage"));
}

static void test_provision_happy_path_sets_tls12_authmode_sni_and_ca() {
  ScriptedStream s;
  addProvisionRules(s);
  tlsctx::Plan plan = testTlsPlan();
  plan.trustedEpochUtc = 0;  // the modem clock is already usable

  tlsctx::Result out;
  runProvision(s, plan, out);

  TEST_ASSERT_TRUE(out.handshakeOk);
  TEST_ASSERT_TRUE(out.clockWasUsable);
  TEST_ASSERT_TRUE(out.caUploadStarted);
  TEST_ASSERT_TRUE(out.caUploaded);
  TEST_ASSERT_EQUAL_UINT32(790u, (uint32_t)out.caUploadLen);
  TEST_ASSERT_TRUE(out.contextConfigured);
  TEST_ASSERT_TRUE(out.contextVerified);
  TEST_ASSERT_EQUAL_INT(3, out.sslversion);
  TEST_ASSERT_EQUAL_INT(1, out.authmode);
  TEST_ASSERT_EQUAL_INT(0, out.ignorelocaltime);
  TEST_ASSERT_EQUAL_INT(1, out.enableSni);
  TEST_ASSERT_TRUE(out.caAssigned);
  TEST_ASSERT_TRUE(out.caFile == "isrgrootx2.pem");
  TEST_ASSERT_TRUE(out.caFileListed);
  TEST_ASSERT_FALSE(out.desynced);
  TEST_ASSERT_FALSE(out.needsTrustedTime);

  // The CA is downloaded to a NEW file name; nothing is deleted.
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDOWN=\"isrgrootx2.pem\",790") !=
                   std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDELE") == std::string::npos);
  // The exact documented context-1 writes were sent.
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"sslversion\",1,3") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"authmode\",1,1") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"enableSNI\",1,1") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"ignorelocaltime\",1,0") !=
                   std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"cacert\",1,\"isrgrootx2.pem\"") !=
                   std::string::npos);
  // Context 0 and the packet-data/IMEI/GNSS settings are never written.
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"sslversion\",0") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("CGDCONT") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("CGACT") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("CGSN") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("CGNSS") == std::string::npos);
  // No HTTPS request is made by the provisioning stage.
  TEST_ASSERT_TRUE(s.tx().find("HTTPINIT") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPACTION") == std::string::npos);
}

static void test_provision_without_trusted_time_stops_before_any_write() {
  ScriptedStream s;
  s.addRule("AT+CCLK?", "+CCLK: \"80/01/01,00:00:00+00\"\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  tlsctx::Plan plan = testTlsPlan();
  plan.trustedEpochUtc = 0;  // no trusted source available

  tlsctx::Result out;
  runProvision(s, plan, out);

  TEST_ASSERT_TRUE(out.needsTrustedTime);
  TEST_ASSERT_FALSE(out.desynced);
  TEST_ASSERT_FALSE(out.caUploaded);
  // NOTHING was written: no CA download, no context write.
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDOWN") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCLK=") == std::string::npos);
}

static void test_provision_sets_clock_from_trusted_utc_then_verifies() {
  ScriptedStream s;
  s.addRule("AT+CCERTDOWN", ">\r\n");
  s.addRule("-----BEGIN CERTIFICATE-----", "OK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=1",
            "+CSSLCFG: 1,3,1,0,300,\"isrgrootx2.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx2.pem\"\r\nOK\r\n");
  // First clock read is unusable; after the write the re-read is usable.
  s.addRule("AT+CCLK?", "+CCLK: \"80/01/01,00:00:00+00\"\r\nOK\r\n", 0,
            std::string(), false, /*once=*/true);
  s.addRule("AT+CCLK?", "+CCLK: \"24/01/01,00:00:00+00\"\r\nOK\r\n", 0,
            std::string(), false, /*once=*/true);
  s.addRule("AT+CCLK=", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  tlsctx::Plan plan = testTlsPlan();
  plan.trustedEpochUtc = 1704067200u;  // 2024-01-01T00:00:00Z

  tlsctx::Result out;
  runProvision(s, plan, out);

  TEST_ASSERT_TRUE(out.clockWritten);
  TEST_ASSERT_TRUE(out.clockWriteOk);
  TEST_ASSERT_TRUE(out.clockAfterUsable);
  TEST_ASSERT_TRUE(out.clockVerifiedClose);  // re-read is close to the trusted UTC
  TEST_ASSERT_TRUE(out.contextVerified);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCLK=\"24/01/01,00:00:00+00\"") != std::string::npos);
}

static void test_provision_desync_sends_nothing_afterwards() {
  ScriptedStream s;
  // No rule for AT+CCLK?: it times out and latches a desync.
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  tlsctx::Plan plan = testTlsPlan();
  tlsctx::Result out;
  runProvision(s, plan, out);

  TEST_ASSERT_TRUE(out.desynced);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDOWN") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=") == std::string::npos);
}

static void test_https_test_binds_the_tls_context() {
  ScriptedStream s;
  addCommonRules(s);
  httpstest::Plan plan = testPlan();
  plan.sslCfgId = 1;  // bind context 1

  AtClient client(s, mockNow, mockDelay, testLimits());
  httpstest::Result out;
  httpstest::run(client, plan, out, nullptr, nullptr);

  TEST_ASSERT_TRUE(out.sslCfgSetOk);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPPARA=\"SSLCFG\",1") != std::string::npos);
}

// ===========================================================================
// Trusted UTC from the device GNSS
// ===========================================================================
static void test_gnss_utc_to_epoch() {
  uint32_t e = 0;
  TEST_ASSERT_TRUE(gnsstime::gnssUtcToEpoch("010124", "000000", e));
  TEST_ASSERT_EQUAL_UINT32(1704067200u, e);  // 2024-01-01T00:00:00Z
  TEST_ASSERT_TRUE(gnsstime::gnssUtcToEpoch("010124", "000000.0", e));
  TEST_ASSERT_EQUAL_UINT32(1704067200u, e);
  TEST_ASSERT_TRUE(gnsstime::gnssUtcToEpoch("290224", "000000", e));   // leap day
  TEST_ASSERT_FALSE(gnsstime::gnssUtcToEpoch("290123", "000000", e));  // not a leap year
  TEST_ASSERT_FALSE(gnsstime::gnssUtcToEpoch("010100", "000000", e));  // year 00
  TEST_ASSERT_FALSE(gnsstime::gnssUtcToEpoch("011324", "000000", e));  // month 13
  TEST_ASSERT_FALSE(gnsstime::gnssUtcToEpoch("320124", "000000", e));  // day 32
  TEST_ASSERT_FALSE(gnsstime::gnssUtcToEpoch("010124", "240000", e));  // hour 24
  TEST_ASSERT_FALSE(gnsstime::gnssUtcToEpoch("", "", e));
}

static void test_read_modem_clock_and_cclk_to_epoch() {
  uint32_t e = 0;
  TEST_ASSERT_TRUE(tlsctx::cclkToEpoch("24/01/01,00:00:00+00", e));
  TEST_ASSERT_EQUAL_UINT32(1704067200u, e);
  TEST_ASSERT_FALSE(tlsctx::cclkToEpoch("24/01/01,00:00:00+08", e));  // non-UTC zone
  TEST_ASSERT_FALSE(tlsctx::cclkToEpoch("80/01/01,00:00:00+00", e));

  ScriptedStream s;
  s.addRule("AT+CCLK?", "+CCLK: \"70/01/01,00:53:40+00\"\r\nOK\r\n", 0,
            std::string(), false, /*once=*/true);
  s.addRule("AT+CCLK?", "+CCLK: \"24/01/01,00:00:00+00\"\r\nOK\r\n", 0,
            std::string(), false, /*once=*/true);
  AtClient client(s, mockNow, mockDelay, testLimits());
  std::string clk;
  bool usable = false;
  bool desync = false;
  TEST_ASSERT_TRUE(tlsctx::readModemClock(client, 300, 1, clk, usable, desync));
  TEST_ASSERT_FALSE(usable);
  TEST_ASSERT_TRUE(clk == "70/01/01,00:53:40+00");
  TEST_ASSERT_TRUE(tlsctx::readModemClock(client, 300, 1, clk, usable, desync));
  TEST_ASSERT_TRUE(usable);
}

static void test_gnss_time_from_gps_is_validated_and_used() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s.addRule("AT+CGNSSINFO", kCgnssQuality2024());  // quality gate query
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);

  TEST_ASSERT_TRUE(out.handshakeOk);
  TEST_ASSERT_TRUE(out.engineReady);
  TEST_ASSERT_TRUE(out.timeFound);
  TEST_ASSERT_EQUAL_UINT32(1704067200u, out.epochUtc);
  TEST_ASSERT_TRUE(out.utcDate == "010124");           // date only, no coordinate
  TEST_ASSERT_TRUE(out.utcTime.rfind("000000", 0) == 0);
  TEST_ASSERT_FALSE(out.desynced);
  TEST_ASSERT_TRUE(out.waitedMs <= 4000u);
  TEST_ASSERT_TRUE(s.tx().find("AT+CGNSSPWR?") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CGPSINFO") != std::string::npos);
}

// FULL path (whole AT responses -> quality decision) for the REAL device layout:
// FOREIGN/Galileo with an EMPTY 2nd count. Coordinates SYNTHETIC.
static void test_gnss_time_full_path_quality_accepts_empty_count_layout() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,14,,05,10,4100.0000,N,02900.0000,E,010124,000000.0,"
            "50.6,0.000,268.62,1.5,0.9,1.2\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);
  TEST_ASSERT_TRUE(out.timeFound);
  TEST_ASSERT_EQUAL_UINT32(1u, out.qualityAcceptedCount);
  TEST_ASSERT_EQUAL_UINT32(0u, out.qualityRejected);
}

// The SAME full path with an EMPTY PDOP/HDOP: the layout is STILL recognised but
// the gate REJECTS it -- a genuine low-quality outcome, NOT a parse failure.
static void test_gnss_time_full_path_quality_rejects_empty_dop() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,14,,05,10,4100.0000,N,02900.0000,E,010124,000000.0,"
            "50.6,0.000,268.62,1.5,,1.2\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);
  TEST_ASSERT_FALSE(out.timeFound);
  TEST_ASSERT_EQUAL_UINT32(0u, out.qualityAcceptedCount);
  TEST_ASSERT_TRUE(out.qualityRejected >= 1u);
}

// FULL path with the REAL device's DECIMAL-DEGREE CGNSSINFO + a good DOP: the
// coordinates are recognised and the quality is ACCEPTED. SYNTHETIC.
static void test_gnss_time_full_path_accepts_decimal_degree_fix() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,14,,05,10,41.0082736,N,29.0123456,E,010124,000000.0,"
            "50.6,0.000,268.62,1.5,0.9,1.2\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);
  TEST_ASSERT_TRUE(out.timeFound);
  TEST_ASSERT_EQUAL_UINT32(1u, out.qualityAcceptedCount);
  TEST_ASSERT_EQUAL_UINT32(0u, out.qualityRejected);
}

// The SAME decimal-degree path with the ON-DEVICE DOP (PDOP 5.61 / HDOP 3.53):
// the coordinates are STILL recognised, but the gate REJECTS the fix -- a genuine
// low-quality outcome, NOT a parse failure.
static void test_gnss_time_full_path_decimal_degree_high_dop_rejected() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,14,,05,10,41.0082736,N,29.0123456,E,010124,000000.0,"
            "50.6,0.000,268.62,5.61,3.53,4.3\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);
  TEST_ASSERT_FALSE(out.timeFound);
  TEST_ASSERT_EQUAL_UINT32(0u, out.qualityAcceptedCount);
  TEST_ASSERT_TRUE(out.qualityRejected >= 1u);
}

static void test_gnss_time_no_fix_reports_reason_and_finishes() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO", "+CGNSSINFO: ,,,,,,,,\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);

  TEST_ASSERT_FALSE(out.timeFound);
  TEST_ASSERT_FALSE(out.desynced);
  TEST_ASSERT_TRUE(out.waitedMs <= 4500u);  // bounded (cap + one command)
  TEST_ASSERT_TRUE(out.reason.find("UTC date/time") != std::string::npos);
}

// The RSA comparison target uses a SEPARATE context (id 2) and a SEPARATE CA
// file (isrgrootx1.pem). Context 1 and the existing isrgrootx2.pem are NEVER
// touched, and nothing is ever deleted.
static void test_provision_context_2_uses_x1_ca_and_leaves_context_1_alone() {
  ScriptedStream s;
  s.addRule("AT+CCERTDOWN", ">\r\n");
  s.addRule("-----BEGIN CERTIFICATE-----", "OK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CCERTLIST", "OK\r\n", 0, std::string(), false, /*once=*/true);
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n", 0,
            std::string(), false, /*once=*/true);
  s.addRule("AT+CCLK?", "+CCLK: \"25/06/07,08:09:10+00\"\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  tlsctx::Plan plan;
  plan.contextId = 2;
  plan.caFileName = "isrgrootx1.pem";
  plan.caPem = tlsctx::kIsrgRootX1Pem;
  plan.caPemLen = tlsctx::kIsrgRootX1PemLen;
  plan.handshakeTimeoutMs = 300;
  plan.handshakeTries = 2;
  plan.commandTimeoutMs = 300;
  plan.promptTimeoutMs = 300;
  plan.certDownTimeoutMs = 500;
  plan.retries = 1;

  tlsctx::Result out;
  runProvision(s, plan, out);

  TEST_ASSERT_TRUE(out.contextConfigured);
  TEST_ASSERT_TRUE(out.contextVerified);
  TEST_ASSERT_EQUAL_INT(3, out.sslversion);       // TLS1.2
  TEST_ASSERT_EQUAL_INT(1, out.authmode);         // server CA
  TEST_ASSERT_EQUAL_INT(0, out.ignorelocaltime);  // time check enforced
  TEST_ASSERT_EQUAL_INT(1, out.enableSni);        // SNI on
  TEST_ASSERT_TRUE(out.caAssigned);
  TEST_ASSERT_TRUE(out.caFile == "isrgrootx1.pem");
  TEST_ASSERT_EQUAL_UINT32(1939u, (uint32_t)out.caUploadLen);
  TEST_ASSERT_EQUAL_INT(2, out.contextId);  // the REAL context, not a fixed "1"
  TEST_ASSERT_FALSE(out.desynced);

  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDOWN=\"isrgrootx1.pem\",1939") !=
                   std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"sslversion\",2,3") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"authmode\",2,1") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"enableSNI\",2,1") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"ignorelocaltime\",2,0") !=
                   std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"cacert\",2,\"isrgrootx1.pem\"") !=
                   std::string::npos);

  // Context 1 and the X2 file are NEVER touched; nothing is deleted.
  TEST_ASSERT_TRUE(s.tx().find("isrgrootx2") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"sslversion\",1") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CSSLCFG=\"cacert\",1") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDELE") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("HTTPINIT") == std::string::npos);
}

static void test_provision_skips_download_when_ca_already_present() {
  ScriptedStream s;
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx2.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=1",
            "+CSSLCFG: 1,3,1,0,300,\"isrgrootx2.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"25/06/07,08:09:10+00\"\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  tlsctx::Plan plan = testTlsPlan();
  tlsctx::Result out;
  runProvision(s, plan, out);

  TEST_ASSERT_TRUE(out.caAlreadyPresent);
  TEST_ASSERT_TRUE(out.caUploaded);
  TEST_ASSERT_FALSE(out.caUploadStarted);
  TEST_ASSERT_TRUE(out.contextVerified);
  TEST_ASSERT_TRUE(out.caFileListed);
  TEST_ASSERT_EQUAL_INT(1, out.contextId);  // the REAL context is reported
  // An existing file is REUSED, never reported as a new download.
  TEST_ASSERT_TRUE(out.reason.find("REUSED") != std::string::npos);
  // Repeated runs never rewrite and never delete anything.
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDOWN") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCERTDELE") == std::string::npos);
}

// ===========================================================================
// Laptop time feed over the USB console (fixed "TIME:<epoch>" format)
// ===========================================================================
static void test_time_feed_message_parser() {
  uint32_t e = 0;
  TEST_ASSERT_TRUE(timefeed::parseMessage("TIME:1704067200", e));
  TEST_ASSERT_EQUAL_UINT32(1704067200u, e);
  TEST_ASSERT_TRUE(timefeed::parseMessage("TIME:1750000000", e));
  TEST_ASSERT_EQUAL_UINT32(1750000000u, e);
  TEST_ASSERT_FALSE(timefeed::parseMessage("TIME:0", e));            // too small
  TEST_ASSERT_FALSE(timefeed::parseMessage("TIME:1704067199", e));   // below the window
  TEST_ASSERT_FALSE(timefeed::parseMessage("TIME:4102444800", e));   // at/above the window
  TEST_ASSERT_FALSE(timefeed::parseMessage("TIME:9999999999", e));   // far future
  TEST_ASSERT_FALSE(timefeed::parseMessage("TIME:99999999999", e));  // > 10 digits
  TEST_ASSERT_FALSE(timefeed::parseMessage("TIME:abc", e));
  TEST_ASSERT_FALSE(timefeed::parseMessage("TIME:", e));
  TEST_ASSERT_FALSE(timefeed::parseMessage("TIME", e));
  TEST_ASSERT_FALSE(timefeed::parseMessage("AT+CCLK?", e));          // not the fixed form
  TEST_ASSERT_FALSE(timefeed::parseMessage("TIME:1704067200 extra", e));
  TEST_ASSERT_FALSE(timefeed::parseMessage("", e));
}

// ===========================================================================
// First real position report (Traccar OsmAnd GET)
// ===========================================================================
static void test_position_url_is_built_with_validated_fields_and_knots_speed() {
  posreport::Options o = testPosOptions();
  gnsstime::FixSnapshot f;
  f.valid = true;
  f.latitude = 41.0082;
  f.longitude = 28.9784;
  f.speedValid = true;
  f.speedKmh = 18.52;  // == 10.00 knots (the OsmAnd speed unit)
  f.courseValid = true;
  f.courseDeg = 45.0;
  f.altitudeValid = true;
  f.altitudeM = 100.0;

  std::string url;
  std::string reason;
  TEST_ASSERT_TRUE(posreport::buildIngestUrl(o, f, 1704067200u, url, reason));
  TEST_ASSERT_TRUE(url.find(
      "?id=tuareg660-01&lat=41.008200&lon=28.978400&timestamp=1704067200") !=
      std::string::npos);
  // Traccar OsmAnd decoder: speed is in KNOTS (verified in the official source).
  TEST_ASSERT_TRUE(url.find("&speed=10.00") != std::string::npos);
  TEST_ASSERT_TRUE(url.find("&bearing=45.0") != std::string::npos);
  TEST_ASSERT_TRUE(url.find("&altitude=100.0") != std::string::npos);
  TEST_ASSERT_TRUE(url.find("&speed=18.52") == std::string::npos);  // NOT km/h

  // Optional fields are OMITTED when their validity flags are false.
  gnsstime::FixSnapshot bare;
  bare.valid = true;
  bare.latitude = 41.0;
  bare.longitude = 29.0;
  TEST_ASSERT_TRUE(posreport::buildIngestUrl(o, bare, 1704067200u, url, reason));
  TEST_ASSERT_TRUE(url.find("&speed=") == std::string::npos);
  TEST_ASSERT_TRUE(url.find("&bearing=") == std::string::npos);
  TEST_ASSERT_TRUE(url.find("&altitude=") == std::string::npos);
}

static void test_position_url_rejects_invalid_stale_and_default_fixes() {
  posreport::Options o = testPosOptions();
  std::string url;
  std::string reason;

  gnsstime::FixSnapshot none;  // valid == false
  TEST_ASSERT_FALSE(posreport::buildIngestUrl(o, none, 1704067200u, url, reason));

  gnsstime::FixSnapshot zero;
  zero.valid = true;
  zero.latitude = 0.0;
  zero.longitude = 0.0;
  TEST_ASSERT_FALSE(posreport::buildIngestUrl(o, zero, 1704067200u, url, reason));
  TEST_ASSERT_TRUE(reason.find("0,0") != std::string::npos);

  gnsstime::FixSnapshot range;
  range.valid = true;
  range.latitude = 91.0;  // out of range
  range.longitude = 29.0;
  TEST_ASSERT_FALSE(posreport::buildIngestUrl(o, range, 1704067200u, url, reason));

  gnsstime::FixSnapshot ok;
  ok.valid = true;
  ok.latitude = 41.0;
  ok.longitude = 29.0;
  TEST_ASSERT_FALSE(posreport::buildIngestUrl(o, ok, 0u, url, reason));  // no epoch

  o.nowEpochUtc = 1704067200u;
  o.maxFixAgeSec = 900;
  TEST_ASSERT_FALSE(
      posreport::buildIngestUrl(o, ok, 1704067200u - 1000u, url, reason));  // stale
  TEST_ASSERT_TRUE(reason.find("fresh") != std::string::npos);
  TEST_ASSERT_TRUE(
      posreport::buildIngestUrl(o, ok, 1704067200u - 100u, url, reason));  // fresh
}

static void test_position_run_requires_root_200_then_sends_once() {
  ScriptedStream s;
  addPositionRules(s, "+HTTPACTION: 0,200,42\r\nOK\r\n");
  posreport::Options o = testPosOptions();
  gnsstime::FixSnapshot f;
  f.valid = true;
  f.latitude = 41.0;
  f.longitude = 29.0;
  posreport::Result out;
  runPosition(s, o, f, 1704067200u, out);

  TEST_ASSERT_TRUE(out.ran);
  TEST_ASSERT_TRUE(out.reachable);
  TEST_ASSERT_EQUAL_INT(200, out.rootStatus);
  TEST_ASSERT_TRUE(out.urlBuilt);
  TEST_ASSERT_TRUE(out.sent);
  TEST_ASSERT_TRUE(out.parsed);
  TEST_ASSERT_EQUAL_INT(200, out.status);
  TEST_ASSERT_FALSE(out.desynced);
  // Bound to the RSA-verified TLS context 2; cleaned up twice (root + ingest).
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPPARA=\"SSLCFG\",2") != std::string::npos);
  TEST_ASSERT_EQUAL_UINT32(2, (uint32_t)countOccurrences(s.tx(), "AT+HTTPINIT"));
  TEST_ASSERT_EQUAL_UINT32(2, (uint32_t)countOccurrences(s.tx(), "AT+HTTPTERM"));
  TEST_ASSERT_TRUE(s.tx().find("id=tuareg660-01") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("&lat=41.000000") != std::string::npos);
}

static void test_position_run_sends_nothing_when_root_not_200() {
  ScriptedStream s;
  addPositionRules(s, "+HTTPACTION: 0,500,0\r\nOK\r\n");
  posreport::Options o = testPosOptions();
  gnsstime::FixSnapshot f;
  f.valid = true;
  f.latitude = 41.0;
  f.longitude = 29.0;
  posreport::Result out;
  runPosition(s, o, f, 1704067200u, out);

  TEST_ASSERT_FALSE(out.reachable);
  TEST_ASSERT_EQUAL_INT(500, out.rootStatus);
  TEST_ASSERT_FALSE(out.urlBuilt);
  TEST_ASSERT_FALSE(out.sent);
  // Only the root GET was attempted; the ingest request was NEVER sent.
  TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)countOccurrences(s.tx(), "AT+HTTPINIT"));
  TEST_ASSERT_TRUE(s.tx().find("&lat=") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("&timestamp=") == std::string::npos);
}

static void test_position_run_sends_nothing_when_fix_invalid() {
  ScriptedStream s;
  addPositionRules(s, "+HTTPACTION: 0,200,0\r\nOK\r\n");
  posreport::Options o = testPosOptions();
  gnsstime::FixSnapshot f;  // valid == false
  posreport::Result out;
  runPosition(s, o, f, 0u, out);

  TEST_ASSERT_TRUE(out.reachable);
  TEST_ASSERT_FALSE(out.urlBuilt);
  TEST_ASSERT_FALSE(out.sent);
  TEST_ASSERT_TRUE(s.tx().find("&lat=") == std::string::npos);
}

static void test_position_run_desync_stops_before_sending() {
  ScriptedStream s;
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  // No rule for AT+HTTPINIT: it times out and latches a desync.
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
  posreport::Options o = testPosOptions();
  gnsstime::FixSnapshot f;
  f.valid = true;
  f.latitude = 41.0;
  f.longitude = 29.0;
  posreport::Result out;
  runPosition(s, o, f, 1704067200u, out);

  TEST_ASSERT_TRUE(out.desynced);
  TEST_ASSERT_FALSE(out.sent);
  TEST_ASSERT_TRUE(s.tx().find("&lat=") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPTERM") == std::string::npos);
}

static void test_gnss_time_captures_fix_only_when_opted_in() {
  // Default (captureFix == false): NO coordinate is copied out (privacy intact).
  {
    ScriptedStream s;
    s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
    s.addRule("AT+CGPSINFO", kCgpsFixed2024());
    s.addRule("AT+CGNSSINFO", kCgnssQuality2024());  // quality gate query
    s.addRule("ATE0", "OK\r\n");
    s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
    gnsstime::Result out;
    runGnssTime(s, testGnssPlan(), out);
    TEST_ASSERT_TRUE(out.timeFound);
    TEST_ASSERT_FALSE(out.fix.valid);  // privacy default preserved
  }
  // Opt-in (captureFix == true): the validated fix IS copied out.
  {
    ScriptedStream s;
    s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
    s.addRule("AT+CGPSINFO", kCgpsFixed2024());
    s.addRule("AT+CGNSSINFO", kCgnssQuality2024());  // quality gate query
    s.addRule("ATE0", "OK\r\n");
    s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);
    gnsstime::Plan p = testGnssPlan();
    p.captureFix = true;
    gnsstime::Result out;
    runGnssTime(s, p, out);
    TEST_ASSERT_TRUE(out.timeFound);
    TEST_ASSERT_TRUE(out.fix.valid);
    TEST_ASSERT_TRUE(out.fix.latitude > 40.0 && out.fix.latitude < 42.0);
    TEST_ASSERT_TRUE(out.fix.longitude > 28.0 && out.fix.longitude < 30.0);
  }
}

// ---------------------------------------------------------------------------
// Bounded recovery during GNSS acquisition: a SINGLE AT+CGPSINFO poll timeout is
// a common transient and must NOT become a permanent desync. Recovery re-proves
// the link with a fixed "AT"; if it cannot, the module stops HONESTLY.
// ---------------------------------------------------------------------------
static void test_gnss_time_resyncs_after_one_poll_timeout_and_continues() {
  ScriptedStream s;
  // Readiness via the READY URC (the engine was OFF) so NO +CGPSINFO probe is
  // sent: the FIRST +CGPSINFO is then the poll, which times out once.
  s.addRule("AT+CGNSSPWR=1", "+CGNSSPWR: READY!\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 0\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "", 0, std::string(), false, /*once=*/true);
  s.addRule("AT+CGPSINFO", kCgpsFixed2024());
  s.addRule("AT+CGNSSINFO", kCgnssQuality2024());  // quality gate query
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);

  TEST_ASSERT_TRUE(out.timeFound);
  TEST_ASSERT_FALSE(out.desynced);
  TEST_ASSERT_TRUE(out.resyncs >= 1u);      // the bounded resync actually ran
  TEST_ASSERT_TRUE(out.polls >= 2u);        // and the search continued afterwards
  TEST_ASSERT_TRUE(out.waitedMs <= 4500u);  // still bounded
}

static void test_gnss_time_resync_failure_is_an_honest_desync() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR=1", "+CGNSSPWR: READY!\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 0\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "", 0, std::string(), false, /*once=*/true);  // poll times out
  s.addRule("ATE0", "OK\r\n");
  // Every "AT" carries a STALE payload before its OK, so sync is never proven.
  s.addRule("AT", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);

  TEST_ASSERT_FALSE(out.timeFound);
  TEST_ASSERT_TRUE(out.desynced);  // honest stop, never a false success
  TEST_ASSERT_EQUAL_UINT32(0u, out.resyncs);
  // The search did NOT continue after the failed recovery.
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(s.tx(), "AT+CGPSINFO"));
}

static void test_gnss_time_repeated_no_fix_answers_end_without_desync() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR=1", "+CGNSSPWR: READY!\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 0\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n");  // well-formed empty answer
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);

  TEST_ASSERT_FALSE(out.timeFound);           // no fix within the budget
  TEST_ASSERT_FALSE(out.desynced);            // NOT a desync -> caller retries
  TEST_ASSERT_EQUAL_UINT32(0u, out.resyncs);  // no recovery was needed
  TEST_ASSERT_TRUE(out.polls >= 1u);
  TEST_ASSERT_TRUE(out.waitedMs <= 4500u);    // the budget is honoured
}

// OPT-IN no-fix CROSS-CHECK: while AT+CGPSINFO reports "no fix", the module may
// ask the SEPARATE AT+CGNSSINFO command ONCE (bounded) and REPORT it -- but the
// probe result is NEVER used as a fix/time and never reaches the caller.
static void test_gnss_time_no_fix_cross_check_probes_cgnss_without_using_it() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR=1", "+CGNSSPWR: READY!\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 0\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n");  // no fix, every poll
  s.addRule("AT+CGNSSINFO", kCgnssQuality2024());            // ...but CGNSSINFO fixed
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Plan p = testGnssPlan();
  p.noFixCgnssProbe = true;
  gnsstime::Result out;
  runGnssTime(s, p, out);

  TEST_ASSERT_TRUE(out.noFixCgnssProbes >= 1u);   // the cross-check actually ran
  TEST_ASSERT_TRUE(out.noFixCgnssWithFix >= 1u);  // ...and CGNSSINFO HAD a fix
  TEST_ASSERT_TRUE(countOccurrences(s.tx(), "AT+CGNSSINFO") >= 1u);
  // The probe is DIAGNOSTIC ONLY: it must NOT become a fix or a UTC, and it must
  // not end the search as a success.
  TEST_ASSERT_FALSE(out.timeFound);
  TEST_ASSERT_EQUAL_UINT32(0u, out.sampleCount);
  TEST_ASSERT_FALSE(out.desynced);
}

// DEFAULT (probe OFF): a no-fix answer must NOT trigger any AT+CGNSSINFO query,
// so the existing behaviour is provably unchanged.
static void test_gnss_time_default_no_fix_does_not_cross_check() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR=1", "+CGNSSPWR: READY!\r\nOK\r\n");
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 0\r\nOK\r\n");
  s.addRule("AT+CGPSINFO", "+CGPSINFO: ,,,,,,,,\r\nOK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  gnsstime::Result out;
  runGnssTime(s, testGnssPlan(), out);  // testGnssPlan(): noFixCgnssProbe == false

  TEST_ASSERT_EQUAL_UINT32(0u, out.noFixCgnssProbes);
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)countOccurrences(s.tx(), "AT+CGNSSINFO"));
}

// ===========================================================================
// OPTIONAL authorized request (A76XX manual §16.2.3: USERDATA, <= 256 chars)
//
// A header may be set for a request, but its REMOVAL is undocumented and
// AT+HTTPTERM's effect on it is unverified. The transport therefore fails
// closed: after a header was applied (or its send failed), NO later request is
// sent. All values below are SYNTHETIC. A fake UART proves the byte-level
// behaviour only -- it is NOT hardware/firmware evidence.
// ===========================================================================
namespace {

const char* const kAuthMarker = "SYNTHETIC-TOKEN-9001";

httpstest::Plan authPlan() {
  httpstest::Plan p = testPlan();
  p.url = "https://example.test/health";  // an ALLOWED https target
  p.experimentalAuthorizedRequest = true;
  p.allowedAuthHost = "example.test";
  p.authHeader = std::string("Authorization: Bearer ") + kAuthMarker;
  return p;
}

// The VERIFIED-HEALTH variant: identical, plus the required pre-cleanup
// (HTTPINIT -> HTTPTERM confirmed -> HTTPINIT) before the header.
httpstest::Plan healthAuthPlan() {
  httpstest::Plan p = authPlan();
  p.requireCleanSessionBeforeHeader = true;
  return p;
}

void collectStage(void* ctx, const char* stage) {
  static_cast<std::vector<std::string>*>(ctx)->push_back(stage);
}

bool anyStageContains(const std::vector<std::string>& stages, const char* needle) {
  for (const std::string& s : stages) {
    if (s.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

}  // namespace

static void test_authorized_request_sets_userdata_and_hides_the_value() {
  ScriptedStream s;
  addCommonRules(s);

  AtClient client(s, mockNow, mockDelay, testLimits());
  std::vector<std::string> stages;
  httpstest::Result out;
  httpstest::run(client, authPlan(), out, collectStage, &stages);

  TEST_ASSERT_TRUE(out.authRequested);
  TEST_ASSERT_TRUE(out.authApplied);
  TEST_ASSERT_FALSE(out.authRefused);
  TEST_ASSERT_EQUAL_INT(200, out.status);

  // The header was set EXPLICITLY, exactly once, with the real value on the wire.
  TEST_ASSERT_EQUAL_UINT32(
      1u, (uint32_t)countOccurrences(s.tx(), "AT+HTTPPARA=\"USERDATA\""));
  const size_t hdrAt = s.tx().find("AT+HTTPPARA=\"USERDATA\"");
  const size_t hdrEnd = s.tx().find("\r\n", hdrAt);
  TEST_ASSERT_TRUE(s.tx().substr(hdrAt, hdrEnd - hdrAt).find(kAuthMarker) !=
                   std::string::npos);
  // The value is NOT part of the URL line.
  const size_t urlAt = s.tx().find("AT+HTTPPARA=\"URL\"");
  const size_t urlEnd = s.tx().find("\r\n", urlAt);
  TEST_ASSERT_EQUAL_STRING(
      "AT+HTTPPARA=\"URL\",\"https://example.test/health\"",
      s.tx().substr(urlAt, urlEnd - urlAt).c_str());

  // It never reaches the reported outputs or a stage name.
  TEST_ASSERT_TRUE(out.reason.find("SYNTHETIC") == std::string::npos);
  TEST_ASSERT_TRUE(out.authBlockReason.find("SYNTHETIC") == std::string::npos);
  TEST_ASSERT_FALSE(anyStageContains(stages, "SYNTHETIC"));

  // LEGACY experimental path (requireCleanSessionBeforeHeader == false): the
  // previous fail-closed contract is UNCHANGED -- the barrier is latched as soon
  // as the header was applied and the cleanup is never "confirmed".
  TEST_ASSERT_FALSE(out.cleanupConfirmed);
  TEST_ASSERT_TRUE(out.headerMayPersist);
  TEST_ASSERT_TRUE(httpstest::authorizationBarrierActive());
}

static void test_authorized_request_is_refused_for_a_foreign_target() {
  ScriptedStream s;
  addCommonRules(s);

  httpstest::Plan plan = authPlan();
  plan.url = "https://evil.test/health";  // NOT the allowed host

  AtClient client(s, mockNow, mockDelay, testLimits());
  httpstest::Result out;
  httpstest::run(client, plan, out, nullptr, nullptr);

  TEST_ASSERT_TRUE(out.authRequested);
  TEST_ASSERT_TRUE(out.authRefused);
  TEST_ASSERT_FALSE(out.authApplied);
  TEST_ASSERT_TRUE(s.tx().empty());  // NOTHING was transmitted
  TEST_ASSERT_FALSE(out.headerMayPersist);
  TEST_ASSERT_FALSE(httpstest::authorizationBarrierActive());
}

static void test_authorized_request_is_refused_for_a_non_https_url() {
  ScriptedStream s;
  addCommonRules(s);

  httpstest::Plan plan = authPlan();
  plan.url = "http://example.test/health";  // plain http is never authorized

  AtClient client(s, mockNow, mockDelay, testLimits());
  httpstest::Result out;
  httpstest::run(client, plan, out, nullptr, nullptr);

  TEST_ASSERT_TRUE(out.authRefused);
  TEST_ASSERT_TRUE(s.tx().empty());
}

static void test_auth_header_length_limit_is_256_characters() {
  // Exactly the documented limit: accepted.
  {
    ScriptedStream s;
    addCommonRules(s);
    httpstest::Plan plan = authPlan();
    plan.authHeader = "X-Long: " + std::string(248, 'a');  // 8 + 248 = 256
    TEST_ASSERT_EQUAL_UINT32(256u, (uint32_t)plan.authHeader.size());

    AtClient client(s, mockNow, mockDelay, testLimits());
    httpstest::Result out;
    httpstest::run(client, plan, out, nullptr, nullptr);
    TEST_ASSERT_TRUE(out.authApplied);
    TEST_ASSERT_EQUAL_UINT32(
        1u, (uint32_t)countOccurrences(s.tx(), "AT+HTTPPARA=\"USERDATA\""));
  }
  httpstest::resetAuthorizationBarrierForTests();

  // One character more: refused BEFORE any transmission.
  {
    ScriptedStream s;
    addCommonRules(s);
    httpstest::Plan plan = authPlan();
    plan.authHeader = "X-Long: " + std::string(249, 'a');  // 257
    TEST_ASSERT_EQUAL_UINT32(257u, (uint32_t)plan.authHeader.size());

    AtClient client(s, mockNow, mockDelay, testLimits());
    httpstest::Result out;
    httpstest::run(client, plan, out, nullptr, nullptr);
    TEST_ASSERT_TRUE(out.authRefused);
    TEST_ASSERT_TRUE(s.tx().empty());
    TEST_ASSERT_TRUE(out.authBlockReason.find("256") != std::string::npos);
  }
}

static void test_auth_header_command_injection_is_refused() {
  // CRLF would end the AT command line and could start a new one.
  {
    ScriptedStream s;
    addCommonRules(s);
    httpstest::Plan plan = authPlan();
    plan.authHeader = "X-A: ok\r\nAT+HTTPTERM";

    AtClient client(s, mockNow, mockDelay, testLimits());
    httpstest::Result out;
    httpstest::run(client, plan, out, nullptr, nullptr);
    TEST_ASSERT_TRUE(out.authRefused);
    TEST_ASSERT_TRUE(s.tx().empty());
  }
  // A quote would break the quoted USERDATA argument.
  {
    ScriptedStream s;
    addCommonRules(s);
    httpstest::Plan plan = authPlan();
    plan.authHeader = "X-A: va\"lue";

    AtClient client(s, mockNow, mockDelay, testLimits());
    httpstest::Result out;
    httpstest::run(client, plan, out, nullptr, nullptr);
    TEST_ASSERT_TRUE(out.authRefused);
    TEST_ASSERT_TRUE(s.tx().empty());
  }
}

static void test_userdata_timeout_latches_the_barrier_and_blocks_the_next_request() {
  ScriptedStream s;
  s.addRule("AT+HTTPPARA=\"USERDATA\"", "");  // never answers -> timeout
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,0\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  AtClient client(s, mockNow, mockDelay, testLimits());
  httpstest::Result out;
  httpstest::run(client, authPlan(), out, nullptr, nullptr);

  TEST_ASSERT_TRUE(out.desynced);
  TEST_ASSERT_FALSE(out.authApplied);
  TEST_ASSERT_TRUE(out.headerMayPersist);  // state is unknown -> unverified
  TEST_ASSERT_TRUE(httpstest::authorizationBarrierActive());
  // HTTPACTION was never reached.
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPACTION") == std::string::npos);

  // A plain request afterwards transmits NOTHING.
  const size_t before = s.tx().size();
  AtClient client2(s, mockNow, mockDelay, testLimits());
  httpstest::Result plain;
  httpstest::run(client2, testPlan(), plain, nullptr, nullptr);
  TEST_ASSERT_TRUE(plain.blockedByAuthBarrier);
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)(s.tx().size() - before));
}

static void test_userdata_rejection_latches_the_barrier_and_sends_no_httpaction() {
  ScriptedStream s;
  s.addRule("AT+HTTPPARA=\"USERDATA\"", "ERROR\r\n");  // clean terminal error
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,0\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", 0, std::string(), /*exact=*/true);

  AtClient client(s, mockNow, mockDelay, testLimits());
  httpstest::Result out;
  httpstest::run(client, authPlan(), out, nullptr, nullptr);

  TEST_ASSERT_FALSE(out.desynced);   // a clean ERROR keeps sync
  TEST_ASSERT_FALSE(out.authApplied);
  TEST_ASSERT_TRUE(out.headerMayPersist);
  TEST_ASSERT_TRUE(httpstest::authorizationBarrierActive());
  TEST_ASSERT_TRUE(out.termSent);    // cleanup still attempted...
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPACTION") == std::string::npos);  // ...but no request
}

// Fake-UART sequence: authorized request first, then a PLAIN request.
// A CONFIRMED cleanup (AT+HTTPTERM) keeps the barrier clear, so the later plain
// request is allowed -- and carries NO USERDATA header: the credential is never
// carried to another request. Byte-level evidence only, NOT hardware proof.
static void test_verified_flow_precleanup_then_confirmed_cleanup_clears_barrier() {
  ScriptedStream s;
  addCommonRules(s);

  {
    AtClient client(s, mockNow, mockDelay, testLimits());
    httpstest::Result health;
    httpstest::run(client, healthAuthPlan(), health, nullptr, nullptr);
    TEST_ASSERT_TRUE(health.preCleanupRequested);
    TEST_ASSERT_TRUE(health.preCleanupOk);
    TEST_ASSERT_TRUE(health.authApplied);
    TEST_ASSERT_TRUE(health.cleanupConfirmed);
    TEST_ASSERT_FALSE(health.headerMayPersist);
    TEST_ASSERT_FALSE(httpstest::authorizationBarrierActive());
    // ORDER: pre-cleanup TERM strictly BEFORE the single USERDATA line, and the
    // final TERM after the action.
    const std::string& tx = s.tx();
    const size_t firstTerm = tx.find("AT+HTTPTERM");
    const size_t userdata = tx.find("AT+HTTPPARA=\"USERDATA\"");
    const size_t action = tx.find("AT+HTTPACTION=0");
    const size_t lastTerm = tx.find("AT+HTTPTERM", action);
    TEST_ASSERT_TRUE(firstTerm != std::string::npos);
    TEST_ASSERT_TRUE(userdata != std::string::npos);
    TEST_ASSERT_TRUE(action != std::string::npos);
    TEST_ASSERT_TRUE(lastTerm != std::string::npos);
    TEST_ASSERT_TRUE(firstTerm < userdata);
    TEST_ASSERT_TRUE(userdata < action);
    TEST_ASSERT_TRUE(action < lastTerm);
    TEST_ASSERT_EQUAL_UINT32(2u, (uint32_t)countOccurrences(tx, "AT+HTTPTERM"));
  }
  const size_t afterHealth = s.tx().size();

  AtClient client2(s, mockNow, mockDelay, testLimits());
  httpstest::Result plain;
  httpstest::run(client2, testPlan(), plain, nullptr, nullptr);

  TEST_ASSERT_FALSE(plain.blockedByAuthBarrier);
  TEST_ASSERT_TRUE(plain.httpInitOk);
  TEST_ASSERT_FALSE(plain.authRequested);
  // The second request is header-less: nothing of the credential travels on.
  TEST_ASSERT_TRUE(s.tx().substr(afterHealth).find("USERDATA") ==
                   std::string::npos);
  TEST_ASSERT_TRUE(s.tx().substr(afterHealth).find(kAuthMarker) ==
                   std::string::npos);
  // The header command exists exactly ONCE in the whole session.
  TEST_ASSERT_EQUAL_UINT32(
      1u, (uint32_t)countOccurrences(s.tx(), "AT+HTTPPARA=\"USERDATA\""));
}

// ---------------------------------------------------------------------------
// The REAL USERDATA wire format (taken from the transport's own helpers) with an
// ECHOING modem. A full, a truncated and a prefix/quote-stripped echo must never
// leave the bare authorization value in the reported response or lastError().
// ---------------------------------------------------------------------------
namespace {

const char* const kEchoHeader = "Authorization: Bearer SYNTHETIC-TOKEN-9001";

void runUserDataEcho(const std::string& echoLine, std::string& response,
                     std::string& lastError, bool& ok) {
  ScriptedStream s;
  s.addRule("AT+HTTPPARA=\"USERDATA\"", echoLine + "\r\nOK\r\n");
  AtClient client(s, mockNow, mockDelay, testLimits());
  const std::string cmd = httpstest::userDataCommand(kEchoHeader);
  const std::string pre = httpstest::userDataPrefix();
  response.clear();
  ok = client.sendSecret(cmd.c_str(), pre.c_str(), response, 300, 0);
  lastError = client.lastError();
}

void assertNoBareAuthValue(const std::string& text) {
  TEST_ASSERT_TRUE(text.find("SYNTHETIC") == std::string::npos);
  TEST_ASSERT_TRUE(text.find("Authorization") == std::string::npos);
  TEST_ASSERT_TRUE(text.find("Bearer") == std::string::npos);
}

}  // namespace

static void test_userdata_full_echo_is_masked_in_response() {
  const std::string cmd = httpstest::userDataCommand(kEchoHeader);
  // WIRE FORMAT: the header argument MUST be quoted (an independent literal, so
  // a prefix/quote mismatch in the transport cannot hide behind the echo test).
  const std::string expected =
      "AT+HTTPPARA=\"USERDATA\",\"" + std::string(kEchoHeader) + "\"";
  TEST_ASSERT_EQUAL_STRING(expected.c_str(), cmd.c_str());
  TEST_ASSERT_TRUE(httpstest::userDataPrefix() ==
                   std::string("AT+HTTPPARA=\"USERDATA\",\""));

  std::string response;
  std::string lastError;
  bool ok = false;
  runUserDataEcho(cmd, response, lastError, ok);

  TEST_ASSERT_TRUE(ok);
  TEST_ASSERT_TRUE(response.find("***") != std::string::npos);
  assertNoBareAuthValue(response);
  assertNoBareAuthValue(lastError);
}

static void test_userdata_truncated_echo_is_masked_in_response() {
  const std::string cmd = httpstest::userDataCommand(kEchoHeader);
  // The echo STOPS in the middle of the secret value.
  const std::string truncated = cmd.substr(0, cmd.size() - 12);
  std::string response;
  std::string lastError;
  bool ok = false;
  runUserDataEcho(truncated, response, lastError, ok);

  TEST_ASSERT_TRUE(ok);
  assertNoBareAuthValue(response);
  assertNoBareAuthValue(lastError);
}

static void test_userdata_prefix_and_quote_stripped_echo_is_masked() {
  // Command name AND the opening quote dropped: only the bare value remains.
  {
    std::string response;
    std::string lastError;
    bool ok = false;
    runUserDataEcho(std::string("USERDATA,") + kEchoHeader, response, lastError, ok);
    TEST_ASSERT_TRUE(ok);
    assertNoBareAuthValue(response);
    assertNoBareAuthValue(lastError);
  }
  // Nothing but the (unterminated) value.
  {
    std::string response;
    std::string lastError;
    bool ok = false;
    runUserDataEcho(kEchoHeader, response, lastError, ok);
    TEST_ASSERT_TRUE(ok);
    assertNoBareAuthValue(response);
    assertNoBareAuthValue(lastError);
  }
}

static void test_experimental_authorized_path_is_off_by_default() {
  ScriptedStream s;
  addCommonRules(s);

  AtClient client(s, mockNow, mockDelay, testLimits());
  httpstest::Result out;
  httpstest::run(client, testPlan(), out, nullptr, nullptr);  // default Plan

  TEST_ASSERT_FALSE(out.authRequested);
  TEST_ASSERT_FALSE(out.authApplied);
  TEST_ASSERT_FALSE(out.headerMayPersist);
  TEST_ASSERT_FALSE(httpstest::authorizationBarrierActive());
  TEST_ASSERT_TRUE(s.tx().find("USERDATA") == std::string::npos);  // normal path
  TEST_ASSERT_TRUE(out.parsed);  // and it still works
}

int main(int, char**) {
  UNITY_BEGIN();

  RUN_TEST(test_success_reports_status_and_never_claims_verification);
  RUN_TEST(test_no_device_id_or_coordinates_are_ever_transmitted);
  RUN_TEST(test_urc_arriving_later_is_read_with_a_bounded_wait);
  RUN_TEST(test_not_attached_is_skip_and_sends_no_http_commands);
  RUN_TEST(test_no_active_context_is_skip_and_sends_no_http_commands);
  RUN_TEST(test_status_zero_is_a_tls_transport_failure);
  RUN_TEST(test_action_status_710_is_ssl_session_not_started);
  RUN_TEST(test_action_status_715_is_a_tls_handshake_failure);
  RUN_TEST(test_urc_timeout_is_unknown_and_httpterm_is_still_sent);
  RUN_TEST(test_httpaction_rejected_cleans_up_and_is_not_a_pass);
  RUN_TEST(test_desync_at_init_sends_nothing_afterwards);
  RUN_TEST(test_desync_before_precheck_sends_no_http_or_packet_commands);
  RUN_TEST(test_httpterm_confirmed_on_the_happy_path_only_once);
  RUN_TEST(test_tls_precheck_reads_only_and_sends_no_https_request);
  RUN_TEST(test_tls_precheck_reports_authmode_needing_a_ca);
  RUN_TEST(test_tls_precheck_parses_ca_sni_and_lists_certificates);
  RUN_TEST(test_tls_precheck_desync_sends_nothing_afterwards);
  RUN_TEST(test_ca_pem_is_the_real_isrg_root_x2);
  RUN_TEST(test_ca_pem_is_the_real_isrg_root_x1);
  RUN_TEST(test_cclk_format_and_usability);
  RUN_TEST(test_provision_happy_path_sets_tls12_authmode_sni_and_ca);
  RUN_TEST(test_provision_without_trusted_time_stops_before_any_write);
  RUN_TEST(test_provision_sets_clock_from_trusted_utc_then_verifies);
  RUN_TEST(test_provision_desync_sends_nothing_afterwards);
  RUN_TEST(test_https_test_binds_the_tls_context);
  RUN_TEST(test_gnss_utc_to_epoch);
  RUN_TEST(test_read_modem_clock_and_cclk_to_epoch);
  RUN_TEST(test_gnss_time_from_gps_is_validated_and_used);
  RUN_TEST(test_gnss_time_full_path_quality_accepts_empty_count_layout);
  RUN_TEST(test_gnss_time_full_path_quality_rejects_empty_dop);
  RUN_TEST(test_gnss_time_full_path_accepts_decimal_degree_fix);
  RUN_TEST(test_gnss_time_full_path_decimal_degree_high_dop_rejected);
  RUN_TEST(test_gnss_time_no_fix_reports_reason_and_finishes);
  RUN_TEST(test_provision_skips_download_when_ca_already_present);
  RUN_TEST(test_provision_context_2_uses_x1_ca_and_leaves_context_1_alone);
  RUN_TEST(test_time_feed_message_parser);
  RUN_TEST(test_position_url_is_built_with_validated_fields_and_knots_speed);
  RUN_TEST(test_position_url_rejects_invalid_stale_and_default_fixes);
  RUN_TEST(test_position_run_requires_root_200_then_sends_once);
  RUN_TEST(test_position_run_sends_nothing_when_root_not_200);
  RUN_TEST(test_position_run_sends_nothing_when_fix_invalid);
  RUN_TEST(test_position_run_desync_stops_before_sending);
  RUN_TEST(test_gnss_time_captures_fix_only_when_opted_in);
  RUN_TEST(test_gnss_time_resyncs_after_one_poll_timeout_and_continues);
  RUN_TEST(test_gnss_time_resync_failure_is_an_honest_desync);
  RUN_TEST(test_gnss_time_repeated_no_fix_answers_end_without_desync);
  RUN_TEST(test_gnss_time_no_fix_cross_check_probes_cgnss_without_using_it);
  RUN_TEST(test_gnss_time_default_no_fix_does_not_cross_check);

  RUN_TEST(test_authorized_request_sets_userdata_and_hides_the_value);
  RUN_TEST(test_authorized_request_is_refused_for_a_foreign_target);
  RUN_TEST(test_authorized_request_is_refused_for_a_non_https_url);
  RUN_TEST(test_auth_header_length_limit_is_256_characters);
  RUN_TEST(test_auth_header_command_injection_is_refused);
  RUN_TEST(test_userdata_timeout_latches_the_barrier_and_blocks_the_next_request);
  RUN_TEST(test_userdata_rejection_latches_the_barrier_and_sends_no_httpaction);
  RUN_TEST(test_verified_flow_precleanup_then_confirmed_cleanup_clears_barrier);
  RUN_TEST(test_userdata_full_echo_is_masked_in_response);
  RUN_TEST(test_userdata_truncated_echo_is_masked_in_response);
  RUN_TEST(test_userdata_prefix_and_quote_stripped_echo_is_masked);
  RUN_TEST(test_experimental_authorized_path_is_off_by_default);

  return UNITY_END();
}
