// ---------------------------------------------------------------------------
// Hardware-free tests for src/health_send.cpp (P2 health transport).
//
// Run with:  pio test -e native -f test_health_send
//
// The transport is DEFAULT OFF and UNCONFIGURED. These tests encode:
//   * disabled / unconfigured -> ZERO AT bytes transmitted;
//   * exact https host + port match, no fragment, no credentials, no AT
//     injection through the URL;
//   * the latched experimental USERDATA barrier blocks the send (no bytes);
//   * the existing healthreport builder supplies the query;
//   * success/failure/desync outcomes come from the bounded httpstest transport.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cstdint>
#include <string>
#include <vector>

#include "at_client.h"
#include "at_stream.h"
#include "health_report.h"
#include "health_send.h"
#include "https_test.h"

namespace {

uint32_t g_now = 0;
uint32_t mockNow() { return g_now; }
void mockDelay(uint32_t ms) { g_now += ms; }

class ScriptedStream : public at::ByteStream {
 public:
  struct Rule {
    std::string token;
    std::string response;
    bool exact;
    bool once;
  };

  void begin() override {}

  int available() override { return static_cast<int>(_rx.size() - _pos); }

  int read() override {
    g_now += 1;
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
        if (r.once) {
          _rules.erase(_rules.begin() + static_cast<long>(i));
        }
        break;
      }
    }
  }

  void addRule(const std::string& token, const std::string& response,
               bool exact = false, bool once = false) {
    Rule r;
    r.token = token;
    r.response = response;
    r.exact = exact;
    r.once = once;
    _rules.push_back(r);
  }

  const std::string& tx() const { return _tx; }

 private:
  std::string _rx;
  size_t _pos = 0;
  std::string _tx;
  std::vector<Rule> _rules;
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

size_t countOccurrences(const std::string& haystack, const std::string& needle) {
  size_t count = 0;
  size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

healthreport::Snapshot testSnapshot() {
  healthreport::Snapshot s;
  s.id = "tuareg660-01";
  s.firmware = "Oct 17 2026 14:00:00";
  s.bootValid = true;
  s.bootCount = 3;
  s.uptimeValid = true;
  s.uptimeMs = 1234;
  return s;
}

healthsend::Plan testPlan() {
  healthsend::Plan p;
  p.enabled = true;
  p.url = "https://example.test/health";
  p.allowedHost = "example.test";
  p.allowedPort = 443;
  p.commandTimeoutMs = 300;
  p.urcTimeoutMs = 500;
  p.retries = 1;
  return p;
}

void addCommonRules(ScriptedStream& s, const char* actionLine) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");
  s.addRule("AT+HTTPACTION", actionLine);
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n", /*exact=*/true);
  s.addRule("AT", "OK\r\n", /*exact=*/true);
}

void runSend(ScriptedStream& s, const healthsend::Plan& plan,
             const healthreport::Snapshot& snap, healthsend::Result& out) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  healthsend::send(client, plan, snap, out, nullptr, nullptr);
}

// --- FAKE transport (tests only; production has NO authenticated transport) --
std::string g_fakeUrl;

void fakeAccepted200(const std::string& url, healthsend::Result& out, void*) {
  g_fakeUrl = url;
  out.handshakeOk = true;
  out.prepared = true;
  out.actionAttempted = true;
  out.parsed = true;
  out.status = 200;
}

void fakeRejected503(const std::string& url, healthsend::Result& out, void*) {
  g_fakeUrl = url;
  out.handshakeOk = true;
  out.prepared = true;
  out.actionAttempted = true;
  out.parsed = true;
  out.status = 503;
}

void fakePreparationFailed(const std::string& url, healthsend::Result& out, void*) {
  g_fakeUrl = url;
  out.handshakeOk = true;
  out.prepared = false;       // HTTPINIT/URL failed
  out.actionAttempted = false;
  out.parsed = false;
  out.reason = "preparation failed";
}

void fakeDesync(const std::string& url, healthsend::Result& out, void*) {
  g_fakeUrl = url;
  out.desynced = true;
  out.reason = "fake desync";
}

void runSendFake(ScriptedStream& s, const healthsend::Plan& plan,
                 const healthreport::Snapshot& snap, healthsend::Result& out,
                 healthsend::TransportFn transport) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  healthsend::sendWithTransport(client, plan, snap, out, transport, nullptr,
                                nullptr, nullptr);
}

}  // namespace

void setUp(void) {
  g_now = 0;
  httpstest::resetAuthorizationBarrierForTests();
}
void tearDown(void) {}

// ===========================================================================
// Default off / unconfigured: ZERO bytes
// ===========================================================================
static void test_disabled_plan_transmits_nothing() {
  ScriptedStream s;
  addCommonRules(s, "+HTTPACTION: 0,200,0\r\nOK\r\n");
  healthsend::Plan p = testPlan();
  p.enabled = false;  // the DEFAULT, even with a URL present

  healthsend::Result out;
  runSend(s, p, testSnapshot(), out);

  TEST_ASSERT_TRUE(out.ran);
  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Disabled);
  TEST_ASSERT_FALSE(out.actionAttempted);
  TEST_ASSERT_TRUE(s.tx().empty());
}

static void test_unconfigured_endpoint_transmits_nothing() {
  ScriptedStream s;
  addCommonRules(s, "+HTTPACTION: 0,200,0\r\nOK\r\n");
  healthsend::Plan p = testPlan();
  p.url.clear();
  p.allowedHost.clear();

  healthsend::Result out;
  runSend(s, p, testSnapshot(), out);

  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::NotConfigured);
  TEST_ASSERT_FALSE(out.actionAttempted);
  TEST_ASSERT_TRUE(s.tx().empty());
}

// ===========================================================================
// Exact target validation
// ===========================================================================
static void test_target_requires_https_exact_host_and_port() {
  std::string why;
  TEST_ASSERT_FALSE(healthsend::validateTarget(
      "http://example.test/health", "example.test", 443, why));
  TEST_ASSERT_TRUE(why.find("https") != std::string::npos);

  TEST_ASSERT_FALSE(healthsend::validateTarget(
      "https://example.test/health#frag", "example.test", 443, why));
  TEST_ASSERT_TRUE(why.find("fragment") != std::string::npos);

  TEST_ASSERT_FALSE(healthsend::validateTarget(
      "https://user:pass@example.test/health", "example.test", 443, why));
  TEST_ASSERT_TRUE(why.find("credentials") != std::string::npos);

  TEST_ASSERT_FALSE(healthsend::validateTarget(
      "https://evil.test/health", "example.test", 443, why));
  TEST_ASSERT_TRUE(why.find("allowed host") != std::string::npos);

  TEST_ASSERT_FALSE(healthsend::validateTarget(
      "https://example.test:8443/health", "example.test", 443, why));
  TEST_ASSERT_TRUE(why.find("port") != std::string::npos);

  TEST_ASSERT_FALSE(healthsend::validateTarget(
      "https://example.test/health", "example.test", 8443, why));

  TEST_ASSERT_FALSE(healthsend::validateTarget(
      "https://example.test/hea\"lth", "example.test", 443, why));

  // Accepted forms: implicit 443, explicit 443, and an endpoint query.
  TEST_ASSERT_TRUE(healthsend::validateTarget(
      "https://example.test/health", "example.test", 443, why));
  TEST_ASSERT_TRUE(healthsend::validateTarget(
      "https://example.test:443/health", "example.test", 443, why));
  TEST_ASSERT_TRUE(healthsend::validateTarget(
      "https://Example.Test/health", "example.test", 443, why));
  TEST_ASSERT_TRUE(healthsend::validateTarget(
      "https://example.test/health?k=v", "example.test", 443, why));
}

static void test_invalid_target_sends_nothing() {
  ScriptedStream s;
  addCommonRules(s, "+HTTPACTION: 0,200,0\r\nOK\r\n");
  healthsend::Plan p = testPlan();
  p.url = "https://evil.test/health";  // not the allowed host

  healthsend::Result out;
  runSend(s, p, testSnapshot(), out);

  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::InvalidTarget);
  TEST_ASSERT_FALSE(out.actionAttempted);
  TEST_ASSERT_TRUE(s.tx().empty());
}

// ===========================================================================
// Barrier / query blockers
// ===========================================================================
static void test_latched_barrier_blocks_without_transmission() {
  httpstest::latchAuthorizationBarrierForTests();
  ScriptedStream s;
  addCommonRules(s, "+HTTPACTION: 0,200,0\r\nOK\r\n");

  healthsend::Result out;
  runSend(s, testPlan(), testSnapshot(), out);

  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Blocked);
  TEST_ASSERT_FALSE(out.actionAttempted);
  TEST_ASSERT_TRUE(s.tx().empty());
  TEST_ASSERT_TRUE(out.reason.find("barrier") != std::string::npos);
}

static void test_unbuildable_query_blocks_without_transmission() {
  ScriptedStream s;
  addCommonRules(s, "+HTTPACTION: 0,200,0\r\nOK\r\n");
  healthreport::Snapshot snap = testSnapshot();
  snap.id.clear();  // buildQuery rejects an empty id

  healthsend::Result out;
  runSend(s, testPlan(), snap, out);

  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Blocked);
  TEST_ASSERT_FALSE(out.actionAttempted);
  TEST_ASSERT_TRUE(s.tx().empty());
}

// ===========================================================================
// Transport outcomes (fake UART; NOT hardware evidence)
// ===========================================================================
// Production entry point: NO authenticated transport exists, so even a fully
// valid target is Blocked before any AT byte (no boolean can open this gate).
static void test_production_transport_blocks_without_device_authentication() {
  ScriptedStream s;
  healthsend::Result out;
  runSend(s, testPlan(), testSnapshot(), out);

  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Blocked);
  TEST_ASSERT_FALSE(out.actionAttempted);
  TEST_ASSERT_FALSE(out.prepared);
  TEST_ASSERT_TRUE(s.tx().empty());
  TEST_ASSERT_TRUE(out.reason.find("authentication") != std::string::npos);
}

static void test_injected_transport_gets_the_validated_url_with_the_query() {
  ScriptedStream s;
  healthsend::Result out;
  runSendFake(s, testPlan(), testSnapshot(), out, fakeAccepted200);

  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Sent);
  TEST_ASSERT_TRUE(out.prepared);
  TEST_ASSERT_TRUE(out.actionAttempted);
  TEST_ASSERT_TRUE(out.parsed);
  TEST_ASSERT_TRUE(out.accepted);
  TEST_ASSERT_TRUE(out.httpOk);
  TEST_ASSERT_EQUAL_INT(200, out.status);
  TEST_ASSERT_FALSE(out.desynced);
  TEST_ASSERT_TRUE(s.tx().empty());  // the fake transport writes no AT bytes

  TEST_ASSERT_TRUE(g_fakeUrl.rfind(
                       "https://example.test/health?v=1&id=tuareg660-01", 0) == 0);
  TEST_ASSERT_TRUE(g_fakeUrl.find("USERDATA") == std::string::npos);
  TEST_ASSERT_TRUE(g_fakeUrl.find("Authorization") == std::string::npos);
}

static void test_injected_503_is_sent_but_not_accepted() {
  ScriptedStream s;
  healthsend::Result out;
  runSendFake(s, testPlan(), testSnapshot(), out, fakeRejected503);

  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Sent);
  TEST_ASSERT_TRUE(out.actionAttempted);
  TEST_ASSERT_TRUE(out.parsed);
  TEST_ASSERT_FALSE(out.accepted);
  TEST_ASSERT_FALSE(out.httpOk);
  TEST_ASSERT_EQUAL_INT(503, out.status);
  TEST_ASSERT_TRUE(s.tx().empty());
}

// Preparation is NOT an attempt: a prepared-but-unattempted request is Failed
// with actionAttempted == false (visible and separate from acceptance).
static void test_preparation_failure_is_not_an_attempt() {
  ScriptedStream s;
  healthsend::Result out;
  runSendFake(s, testPlan(), testSnapshot(), out, fakePreparationFailed);

  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Failed);
  TEST_ASSERT_FALSE(out.prepared);
  TEST_ASSERT_FALSE(out.actionAttempted);
  TEST_ASSERT_FALSE(out.accepted);
  TEST_ASSERT_EQUAL_INT(-1, out.status);
  TEST_ASSERT_TRUE(out.reason.find("preparation") != std::string::npos);
  TEST_ASSERT_TRUE(s.tx().empty());
}

static void test_injected_desync_is_reported_without_further_action() {
  ScriptedStream s;
  healthsend::Result out;
  runSendFake(s, testPlan(), testSnapshot(), out, fakeDesync);

  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Desynced);
  TEST_ASSERT_TRUE(out.desynced);
  TEST_ASSERT_FALSE(out.accepted);
  TEST_ASSERT_TRUE(s.tx().empty());
}

int main(int, char**) {
  UNITY_BEGIN();

  RUN_TEST(test_disabled_plan_transmits_nothing);
  RUN_TEST(test_unconfigured_endpoint_transmits_nothing);
  RUN_TEST(test_target_requires_https_exact_host_and_port);
  RUN_TEST(test_invalid_target_sends_nothing);
  RUN_TEST(test_latched_barrier_blocks_without_transmission);
  RUN_TEST(test_unbuildable_query_blocks_without_transmission);
  RUN_TEST(test_production_transport_blocks_without_device_authentication);
  RUN_TEST(test_injected_transport_gets_the_validated_url_with_the_query);
  RUN_TEST(test_injected_503_is_sent_but_not_accepted);
  RUN_TEST(test_preparation_failure_is_not_an_attempt);
  RUN_TEST(test_injected_desync_is_reported_without_further_action);

  return UNITY_END();
}
