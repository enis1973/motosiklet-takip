// ---------------------------------------------------------------------------
// Hardware-free tests for src/userdata_probe.cpp.
//
// Run with:  pio test -e native
//
// The probe is a SEPARATE diagnostic image: it must never guess a target and it
// must never be usable by the normal tracking path. These tests encode that:
//   * an UNCONFIGURED plan transmits NOTHING (no AT, no HTTP) and says why;
//   * only an https URL on the allowed host is accepted;
//   * the sequence sets synthetic X-Moto-Probe headers explicitly per request
//     (A, then an overwrite with B in the SAME HTTPINIT session), then does
//     HTTPTERM/HTTPINIT and sends a request WITHOUT a header;
//   * the device never claims that HTTPTERM cleared USERDATA: only the
//     server-side raw-header records can decide retention/overwrite/after-TERM;
//   * a timeout/timeout-like failure stops and reports a desync honestly.
//
// All header values are SYNTHETIC. The fake UART proves byte-level behaviour
// only; it is NOT hardware/firmware evidence.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cstdint>
#include <string>
#include <vector>

#include "at_client.h"
#include "at_stream.h"
#include "userdata_probe.h"

namespace {

uint32_t g_now = 0;
uint32_t mockNow() { return g_now; }
void mockDelay(uint32_t ms) { g_now += ms; }

// --- Scripted stream (same shape used by the other host suites) ------------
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
    g_now += 1;  // time passes while bytes are shifted out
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

const char* const kRun = "20260101";

userdataprobe::Plan testPlan() {
  userdataprobe::Plan p;
  p.baseUrl = "https://example.test/probe";
  p.allowedHost = "example.test";
  p.sslCfgId = 2;
  p.runId = 20260101u;
  p.commandTimeoutMs = 300;
  p.urcTimeoutMs = 500;
  return p;
}

void addCommonRules(ScriptedStream& s) {
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  s.addRule("AT+HTTPINIT", "OK\r\n");
  s.addRule("AT+HTTPPARA", "OK\r\n");  // URL + SSLCFG + USERDATA
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,200,0\r\nOK\r\n");
  s.addRule("AT+HTTPTERM", "OK\r\n");
  s.addRule("ATE0", "OK\r\n", /*exact=*/true);
  s.addRule("AT", "OK\r\n", /*exact=*/true);
}

void runProbe(ScriptedStream& s, const userdataprobe::Plan& plan,
              userdataprobe::Result& out) {
  AtClient client(s, mockNow, mockDelay, testLimits());
  userdataprobe::run(client, plan, out, nullptr, nullptr);
}

}  // namespace

void setUp(void) { g_now = 0; }
void tearDown(void) {}

// ===========================================================================
// Fail closed: no configured/verified target -> nothing is transmitted
// ===========================================================================
static void test_unconfigured_plan_transmits_nothing() {
  ScriptedStream s;
  addCommonRules(s);

  userdataprobe::Plan plan;  // empty URL/host, run id 0
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_TRUE(out.ran);
  TEST_ASSERT_FALSE(out.completed);
  TEST_ASSERT_FALSE(userdataprobe::configured(plan));
  TEST_ASSERT_TRUE(s.tx().empty());  // NOT EVEN the AT handshake was sent
  TEST_ASSERT_TRUE(out.reason.find("NOT configured") != std::string::npos);
}

static void test_url_without_run_id_is_unconfigured() {
  ScriptedStream s;
  addCommonRules(s);

  userdataprobe::Plan plan = testPlan();
  plan.runId = 0;  // unconfigured run id
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_FALSE(userdataprobe::configured(plan));
  TEST_ASSERT_TRUE(s.tx().empty());
  TEST_ASSERT_TRUE(out.reason.find("run id") != std::string::npos);
}

static void test_plain_http_target_is_refused_without_transmission() {
  ScriptedStream s;
  addCommonRules(s);

  userdataprobe::Plan plan = testPlan();
  plan.baseUrl = "http://example.test/probe";  // never authorized
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_FALSE(userdataprobe::configured(plan));
  TEST_ASSERT_TRUE(s.tx().empty());
}

static void test_foreign_host_is_refused_without_transmission() {
  ScriptedStream s;
  addCommonRules(s);

  userdataprobe::Plan plan = testPlan();
  plan.baseUrl = "https://evil.test/probe";  // not the allowed host
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_FALSE(userdataprobe::configured(plan));
  TEST_ASSERT_TRUE(s.tx().empty());
}

static void test_url_with_fragment_is_refused_without_transmission() {
  ScriptedStream s;
  addCommonRules(s);

  userdataprobe::Plan plan = testPlan();
  plan.baseUrl = "https://example.test/probe#frag";  // fragment not allowed
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_FALSE(userdataprobe::configured(plan));
  TEST_ASSERT_TRUE(s.tx().empty());
  TEST_ASSERT_TRUE(out.reason.find("fragment") != std::string::npos);
}

// ===========================================================================
// The sequence: baseline, apply A, overwrite B, HTTPTERM/HTTPINIT, no header
// ===========================================================================
static void test_probe_sequence_sets_synthetic_headers_and_never_a_credential() {
  ScriptedStream s;
  addCommonRules(s);

  const userdataprobe::Plan plan = testPlan();
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_TRUE(out.handshakeOk);
  TEST_ASSERT_TRUE(out.preconditionsOk);
  TEST_ASSERT_TRUE(out.completed);
  TEST_ASSERT_FALSE(out.desynced);
  TEST_ASSERT_EQUAL_INT(200, out.baseline.status);
  TEST_ASSERT_TRUE(out.appliedA.headerSet);
  TEST_ASSERT_TRUE(out.overwrittenB.headerSet);
  TEST_ASSERT_TRUE(out.afterTerm.urlSet);
  TEST_ASSERT_FALSE(out.afterTerm.headerSet);  // R3 sends NO USERDATA

  const std::string& tx = s.tx();

  // Four requests, two sessions, two confirmed HTTPTERMs.
  TEST_ASSERT_EQUAL_UINT32(4u, (uint32_t)countOccurrences(tx, "AT+HTTPACTION"));
  TEST_ASSERT_EQUAL_UINT32(2u, (uint32_t)countOccurrences(tx, "AT+HTTPINIT"));
  TEST_ASSERT_EQUAL_UINT32(2u, (uint32_t)countOccurrences(tx, "AT+HTTPTERM"));

  // Exactly two USERDATA headers: A then B, both synthetic and run-tagged.
  TEST_ASSERT_EQUAL_UINT32(
      2u, (uint32_t)countOccurrences(tx, "AT+HTTPPARA=\"USERDATA\""));
  TEST_ASSERT_TRUE(tx.find(std::string("X-Moto-Probe: A-") + kRun) !=
                   std::string::npos);
  TEST_ASSERT_TRUE(tx.find(std::string("X-Moto-Probe: B-") + kRun) !=
                   std::string::npos);
  TEST_ASSERT_TRUE(tx.find("Authorization") == std::string::npos);
  TEST_ASSERT_TRUE(tx.find("Bearer") == std::string::npos);

  // Ordering: R0 (step=0) comes BEFORE the first header; A before step=1;
  // B before step=2; step=3 after the re-init and with no header after it.
  const size_t step0 = tx.find("step=0");
  const size_t aAt = tx.find(std::string("X-Moto-Probe: A-"));
  const size_t step1 = tx.find("step=1");
  const size_t bAt = tx.find(std::string("X-Moto-Probe: B-"));
  const size_t step2 = tx.find("step=2");
  const size_t secondInit = tx.find("AT+HTTPINIT", tx.find("AT+HTTPINIT") + 1);
  const size_t step3 = tx.find("step=3");
  TEST_ASSERT_TRUE(step0 != std::string::npos);
  TEST_ASSERT_TRUE(step0 < aAt);
  TEST_ASSERT_TRUE(aAt < step1);
  TEST_ASSERT_TRUE(step1 < bAt);
  TEST_ASSERT_TRUE(bAt < step2);
  TEST_ASSERT_TRUE(secondInit != std::string::npos);
  TEST_ASSERT_TRUE(secondInit < step3);
  // No USERDATA is sent in the post-HTTPTERM session.
  TEST_ASSERT_TRUE(tx.substr(secondInit).find("USERDATA") == std::string::npos);

  // The run id and step number are the ONLY query parameters added.
  TEST_ASSERT_EQUAL_UINT32(
      4u, (uint32_t)countOccurrences(tx, std::string("run=") + kRun + "&step="));
}

static void test_probe_uses_ampersand_when_the_base_url_has_a_query() {
  ScriptedStream s;
  addCommonRules(s);

  userdataprobe::Plan plan = testPlan();
  plan.baseUrl = "https://example.test/probe?k=v";
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_TRUE(out.completed);
  TEST_ASSERT_TRUE(s.tx().find("?k=v&run=20260101&step=0") != std::string::npos);
}

// ===========================================================================
// Failure paths
// ===========================================================================
static void test_userdata_timeout_stops_with_a_desync_and_no_further_request() {
  ScriptedStream s;
  // The applied-header command never answers -> the AtClient latches a desync.
  s.addRule("AT+HTTPPARA=\"USERDATA\"", "");
  addCommonRules(s);

  const userdataprobe::Plan plan = testPlan();
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_FALSE(out.completed);
  TEST_ASSERT_TRUE(out.desynced);
  TEST_ASSERT_FALSE(out.appliedA.headerSet);
  TEST_ASSERT_TRUE(out.reason.find("desynchronised") != std::string::npos);
  // Only the baseline request was sent; no HTTPTERM is attempted after a latch.
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(s.tx(), "AT+HTTPACTION"));
  TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)countOccurrences(s.tx(), "AT+HTTPTERM"));
}

static void test_baseline_rejection_stops_after_a_best_effort_httpterm() {
  ScriptedStream s;
  // Baseline (first) request is rejected; later rules exist but are not reached.
  s.addRule("AT+HTTPACTION", "ERROR\r\n", false, /*once=*/true);
  addCommonRules(s);

  const userdataprobe::Plan plan = testPlan();
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_FALSE(out.completed);
  TEST_ASSERT_FALSE(out.desynced);
  TEST_ASSERT_TRUE(out.firstInitOk);
  TEST_ASSERT_TRUE(out.firstTermOk);  // best-effort cleanup, clearly reported
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(s.tx(), "AT+HTTPACTION"));
  TEST_ASSERT_TRUE(s.tx().find("USERDATA") == std::string::npos);  // never reached
  TEST_ASSERT_TRUE(out.reason.find("stopped") != std::string::npos);
}

int main(int, char**) {
  UNITY_BEGIN();

  RUN_TEST(test_unconfigured_plan_transmits_nothing);
  RUN_TEST(test_url_without_run_id_is_unconfigured);
  RUN_TEST(test_plain_http_target_is_refused_without_transmission);
  RUN_TEST(test_foreign_host_is_refused_without_transmission);
  RUN_TEST(test_url_with_fragment_is_refused_without_transmission);
  RUN_TEST(test_probe_sequence_sets_synthetic_headers_and_never_a_credential);
  RUN_TEST(test_probe_uses_ampersand_when_the_base_url_has_a_query);
  RUN_TEST(test_userdata_timeout_stops_with_a_desync_and_no_further_request);
  RUN_TEST(test_baseline_rejection_stops_after_a_best_effort_httpterm);

  return UNITY_END();
}
