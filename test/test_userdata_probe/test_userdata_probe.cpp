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

#include <cstring>

#include "at_client.h"
#include "at_stream.h"
#include "gnss_time.h"
#include "probe_boot.h"
#include "tls_context.h"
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

// ===========================================================================
// BOOT PREPARATION (src/probe_boot.cpp): the probe may only run AFTER a trusted
// GNSS UTC, a verified TLS context and PDP readiness. Until then the wire must
// carry NEITHER a USERDATA header NOR any HTTPACTION.
// ===========================================================================
probeboot::Plan testBootPlan() {
  probeboot::Plan bp;
  bp.probe = testPlan();
  bp.budgetMs = 600000;
  bp.commandTimeoutMs = 400;

  bp.gnss.maxWaitMs = 2000;
  bp.gnss.commandTimeoutMs = 300;
  bp.gnss.powerTimeoutMs = 300;
  bp.gnss.readyWaitMs = 200;
  bp.gnss.offConfirmWaitMs = 200;
  bp.gnss.probeTimeoutMs = 200;
  bp.gnss.maxProbeRounds = 1;
  bp.gnss.maxOffConfirmAttempts = 1;
  bp.gnss.allowRecovery = false;
  bp.gnss.retries = 0;
  bp.gnss.captureFix = false;  // UTC only, never a position

  bp.tls.contextId = 2;
  bp.tls.caFileName = "isrgrootx1.pem";
  bp.tls.caPem = "-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----\n";
  bp.tls.caPemLen = std::strlen(bp.tls.caPem);
  bp.tls.commandTimeoutMs = 400;
  bp.tls.promptTimeoutMs = 300;
  bp.tls.certDownTimeoutMs = 400;
  bp.tls.retries = 0;
  return bp;
}

void assertZeroProbeTraffic(const ScriptedStream& s) {
  TEST_ASSERT_TRUE(s.tx().find("USERDATA") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPACTION") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("AT+HTTPINIT") == std::string::npos);
}

static void test_probe_boot_refuses_http_without_trusted_gnss_utc() {
  ScriptedStream s;
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", /*exact=*/true);
  AtClient client(s, mockNow, mockDelay, testLimits());
  client.begin();

  probeboot::Plan bp = testBootPlan();
  probeboot::Result br;
  probeboot::run(client, mockNow, mockDelay, bp, br);

  TEST_ASSERT_EQUAL_INT((int)probeboot::Result::State::NotReady, (int)br.state);
  TEST_ASSERT_FALSE(br.probeRan);
  TEST_ASSERT_FALSE(br.gnssOk);
  TEST_ASSERT_FALSE(br.reason.empty());
  assertZeroProbeTraffic(s);
}

static void test_probe_boot_refuses_http_when_the_clock_is_not_verifiable() {
  ScriptedStream s;
  // GNSS gives a trusted UTC... (same fixtures the verified gnsstime flow uses)
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO",
            "+CGPSINFO: 4100.0000,N,02900.0000,E,010124,000000.0,10.0,0.0,0.0\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,"
            "50.0,0.0,0.0,1.5,0.9,1.2\r\nOK\r\n");
  // ... but the modem clock stays UNUSABLE even after the write.
  s.addRule("AT+CCLK?", "+CCLK: \"80/01/01,00:00:00+00\"\r\nOK\r\n");
  s.addRule("AT+CCLK=", "OK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  addCommonRules(s);

  AtClient client(s, mockNow, mockDelay, testLimits());
  client.begin();
  probeboot::Plan bp = testBootPlan();
  probeboot::Result br;
  probeboot::run(client, mockNow, mockDelay, bp, br);

  TEST_ASSERT_EQUAL_INT((int)probeboot::Result::State::NotReady, (int)br.state);
  TEST_ASSERT_TRUE(br.gnssOk);            // the UTC WAS obtained
  TEST_ASSERT_TRUE(br.trustedUtc != 0u);
  TEST_ASSERT_FALSE(br.clockOk);          // ... but it could not be verified
  TEST_ASSERT_FALSE(br.probeRan);
  assertZeroProbeTraffic(s);
}

static void test_probe_boot_budget_stop_sends_no_http() {
  ScriptedStream s;
  s.addRule("ATE0", "OK\r\n");
  s.addRule("AT", "OK\r\n", /*exact=*/true);
  AtClient client(s, mockNow, mockDelay, testLimits());
  client.begin();

  probeboot::Plan bp = testBootPlan();
  bp.budgetMs = 0;  // every stage check trips immediately
  probeboot::Result br;
  probeboot::run(client, mockNow, mockDelay, bp, br);

  TEST_ASSERT_EQUAL_INT((int)probeboot::Result::State::NotReady, (int)br.state);
  TEST_ASSERT_TRUE(br.reason.find("budget") != std::string::npos);
  assertZeroProbeTraffic(s);
}

static void test_probe_boot_ready_runs_the_sequence_after_the_preconditions() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO",
            "+CGPSINFO: 4100.0000,N,02900.0000,E,010124,000000.0,10.0,0.0,0.0\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,"
            "50.0,0.0,0.0,1.5,0.9,1.2\r\nOK\r\n");
  // First clock read unusable, the re-read after the write is usable.
  s.addRule("AT+CCLK?", "+CCLK: \"80/01/01,00:00:00+00\"\r\nOK\r\n", false,
            /*once=*/true);
  s.addRule("AT+CCLK?", "+CCLK: \"24/01/01,00:00:00+00\"\r\nOK\r\n", false,
            /*once=*/true);
  s.addRule("AT+CCLK=", "OK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  addCommonRules(s);

  AtClient client(s, mockNow, mockDelay, testLimits());
  client.begin();
  probeboot::Plan bp = testBootPlan();
  probeboot::Result br;
  probeboot::run(client, mockNow, mockDelay, bp, br);

  TEST_ASSERT_EQUAL_INT((int)probeboot::Result::State::ProbeRan, (int)br.state);
  TEST_ASSERT_TRUE(br.gnssOk);
  TEST_ASSERT_TRUE(br.clockOk);
  TEST_ASSERT_TRUE(br.caOk);
  TEST_ASSERT_TRUE(br.contextOk);
  TEST_ASSERT_TRUE(br.pdpOk);
  TEST_ASSERT_TRUE(br.probeRan);
  TEST_ASSERT_TRUE(br.probe.completed);

  const std::string& tx = s.tx();
  // The synthetic headers may only appear AFTER the verified context and PDP.
  const size_t firstUserData = tx.find("USERDATA");
  TEST_ASSERT_TRUE(firstUserData != std::string::npos);
  TEST_ASSERT_TRUE(tx.find("AT+CCERTLIST") < firstUserData);
  TEST_ASSERT_TRUE(tx.find("AT+CSSLCFG=") < firstUserData);
  TEST_ASSERT_TRUE(tx.find("AT+CGACT?") < firstUserData);
  // The full sequence: exactly four requests (R0, A, B, R3) and A before B.
  TEST_ASSERT_EQUAL_UINT32(4u, (uint32_t)countOccurrences(tx, "AT+HTTPACTION"));
  TEST_ASSERT_TRUE(countOccurrences(tx, "A-20260101") >= 1u);
  TEST_ASSERT_TRUE(countOccurrences(tx, "B-20260101") >= 1u);
}

// A PLAUSIBLE but DIFFERENT date is NOT verification: the modem clock is already
// "usable", so tlsctx never writes it (and never computes clockVerifiedClose);
// the probe must compare it with the trusted GNSS UTC itself and STOP.
static void test_probe_boot_refuses_a_plausible_but_different_clock() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO",
            "+CGPSINFO: 4100.0000,N,02900.0000,E,010124,000000.0,10.0,0.0,0.0\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,"
            "50.0,0.0,0.0,1.5,0.9,1.2\r\nOK\r\n");
  // USABLE but ~5 months away from the GNSS UTC (2024-01-01).
  s.addRule("AT+CCLK?", "+CCLK: \"24/06/07,08:09:10+00\"\r\nOK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  addCommonRules(s);

  AtClient client(s, mockNow, mockDelay, testLimits());
  client.begin();
  probeboot::Plan bp = testBootPlan();
  probeboot::Result br;
  probeboot::run(client, mockNow, mockDelay, bp, br);

  TEST_ASSERT_EQUAL_INT((int)probeboot::Result::State::NotReady, (int)br.state);
  TEST_ASSERT_TRUE(br.gnssOk);
  TEST_ASSERT_FALSE(br.clockOk);            // usable is NOT verified
  TEST_ASSERT_TRUE(br.clockDiffSec > 900u); // the measured gap is reported
  TEST_ASSERT_TRUE(br.reason.find("CLOSE") != std::string::npos);
  assertZeroProbeTraffic(s);
}

// An ALREADY-correct clock must NOT be rewritten: closeness to the trusted GNSS
// UTC is the gate, so the probe proceeds without demanding a clock write (tlsctx
// writes nothing here and therefore never computes clockVerifiedClose).
static void test_probe_boot_accepts_an_already_correct_clock() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO",
            "+CGPSINFO: 4100.0000,N,02900.0000,E,010124,000000.0,10.0,0.0,0.0\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,"
            "50.0,0.0,0.0,1.5,0.9,1.2\r\nOK\r\n");
  // Usable AND identical to the trusted GNSS UTC (2024-01-01 00:00:00Z).
  s.addRule("AT+CCLK?", "+CCLK: \"24/01/01,00:00:00+00\"\r\nOK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  addCommonRules(s);

  AtClient client(s, mockNow, mockDelay, testLimits());
  client.begin();
  probeboot::Plan bp = testBootPlan();
  probeboot::Result br;
  probeboot::run(client, mockNow, mockDelay, bp, br);

  TEST_ASSERT_EQUAL_INT((int)probeboot::Result::State::ProbeRan, (int)br.state);
  TEST_ASSERT_TRUE(br.gnssOk);
  TEST_ASSERT_TRUE(br.clockOk);                // close, so accepted
  TEST_ASSERT_FALSE(br.tls.clockWritten);      // ... and NOT rewritten
  TEST_ASSERT_TRUE(br.clockDiffSec <= 900u);
  TEST_ASSERT_TRUE(br.probeRan);
  TEST_ASSERT_TRUE(br.probe.completed);
  TEST_ASSERT_TRUE(s.tx().find("AT+CCLK=\"") == std::string::npos);
  TEST_ASSERT_EQUAL_UINT32(4u,
                           (uint32_t)countOccurrences(s.tx(), "AT+HTTPACTION"));
}

// The REAL probe endpoint answers 200 only: a 503, a 7xx module/TLS error or an
// unparseable result is a FAILED exchange and must stop the sequence BEFORE the
// first USERDATA header. An accepted HTTPTERM is not treated as cleanup proof.
static void test_failed_baseline_never_writes_a_userdata_header() {
  const char* const responses[3] = {
      "+HTTPACTION: 0,715,0\r\nOK\r\n",
      "+HTTPACTION: 0,503,0\r\nOK\r\n",
      "ERROR\r\n",
  };
  const int expected[3] = {715, 503, -1};

  for (size_t i = 0; i < 3; ++i) {
    ScriptedStream s;
    s.addRule("AT+HTTPACTION", responses[i], false, /*once=*/true);
    addCommonRules(s);

    const userdataprobe::Plan plan = testPlan();
    userdataprobe::Result out;
    runProbe(s, plan, out);

    TEST_ASSERT_FALSE(out.completed);
    TEST_ASSERT_FALSE(out.desynced);
    TEST_ASSERT_EQUAL_INT(expected[i], out.baseline.status);
    TEST_ASSERT_TRUE(out.firstInitOk);
    TEST_ASSERT_TRUE(out.firstTermOk);  // best effort only, never a success
    TEST_ASSERT_EQUAL_UINT32(1u,
                             (uint32_t)countOccurrences(s.tx(), "AT+HTTPACTION"));
    TEST_ASSERT_TRUE(s.tx().find("USERDATA") == std::string::npos);
    TEST_ASSERT_TRUE(s.tx().find("step=1") == std::string::npos);
    TEST_ASSERT_TRUE(out.reason.find("200") != std::string::npos);
    TEST_ASSERT_TRUE(out.reason.find("best-effort") != std::string::npos);
  }
}

// BaselineOnly on a FAILED R0 is NOT a completed baseline.
static void test_baseline_only_does_not_complete_on_a_failed_r0() {
  ScriptedStream s;
  s.addRule("AT+HTTPACTION", "+HTTPACTION: 0,503,0\r\nOK\r\n", false,
            /*once=*/true);
  addCommonRules(s);

  userdataprobe::Plan plan = testPlan();
  plan.sequence = userdataprobe::Sequence::BaselineOnly;
  userdataprobe::Result out;
  runProbe(s, plan, out);

  TEST_ASSERT_FALSE(out.completed);
  TEST_ASSERT_EQUAL_INT(503, out.baseline.status);
  TEST_ASSERT_EQUAL_UINT32(1u,
                           (uint32_t)countOccurrences(s.tx(), "AT+HTTPACTION"));
  TEST_ASSERT_TRUE(s.tx().find("USERDATA") == std::string::npos);
  TEST_ASSERT_TRUE(s.tx().find("step=1") == std::string::npos);
  TEST_ASSERT_TRUE(out.reason.find("503") != std::string::npos);
}

// BaselineOnly: EXACTLY ONE request, headerless, step=0, and NO USERDATA write.
static void test_probe_sequence_baseline_only_sends_one_headerless_request() {
  ScriptedStream s;
  s.addRule("AT+CGNSSPWR?", "+CGNSSPWR: 1\r\nOK\r\n");
  s.addRule("AT+CGPSINFO",
            "+CGPSINFO: 4100.0000,N,02900.0000,E,010124,000000.0,10.0,0.0,0.0\r\nOK\r\n");
  s.addRule("AT+CGNSSINFO",
            "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,"
            "50.0,0.0,0.0,1.5,0.9,1.2\r\nOK\r\n");
  s.addRule("AT+CCLK?", "+CCLK: \"80/01/01,00:00:00+00\"\r\nOK\r\n", false,
            /*once=*/true);
  s.addRule("AT+CCLK?", "+CCLK: \"24/01/01,00:00:00+00\"\r\nOK\r\n", false,
            /*once=*/true);
  s.addRule("AT+CCLK=", "OK\r\n");
  s.addRule("AT+CCERTLIST", "+CCERTLIST: \"isrgrootx1.pem\"\r\nOK\r\n");
  s.addRule("AT+CSSLCFG=\"", "OK\r\n");
  s.addRule("AT+CSSLCFG=2",
            "+CSSLCFG: 2,3,1,0,300,\"isrgrootx1.pem\",\"\",\"\",\"\",1\r\nOK\r\n");
  s.addRule("AT+CGATT?", "+CGATT: 1\r\nOK\r\n");
  s.addRule("AT+CGACT?", "+CGACT: 1,1\r\nOK\r\n");
  addCommonRules(s);

  AtClient client(s, mockNow, mockDelay, testLimits());
  client.begin();
  probeboot::Plan bp = testBootPlan();
  bp.probe.sequence = userdataprobe::Sequence::BaselineOnly;
  probeboot::Result br;
  probeboot::run(client, mockNow, mockDelay, bp, br);

  TEST_ASSERT_EQUAL_INT((int)probeboot::Result::State::ProbeRan, (int)br.state);
  TEST_ASSERT_TRUE(br.probe.completed);
  const std::string& tx = s.tx();
  // ONE HTTPACTION, and it is the headerless R0 (step=0) ...
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(tx, "AT+HTTPACTION"));
  TEST_ASSERT_TRUE(tx.find("step=0") != std::string::npos);
  // ... NO USERDATA header at all, and no A/B synthetic values.
  TEST_ASSERT_TRUE(tx.find("USERDATA") == std::string::npos);
  TEST_ASSERT_TRUE(tx.find("A-20260101") == std::string::npos);
  TEST_ASSERT_TRUE(tx.find("B-20260101") == std::string::npos);
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(tx, "AT+HTTPINIT"));
  TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)countOccurrences(tx, "AT+HTTPTERM"));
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
  RUN_TEST(test_probe_boot_refuses_http_without_trusted_gnss_utc);
  RUN_TEST(test_probe_boot_refuses_http_when_the_clock_is_not_verifiable);
  RUN_TEST(test_probe_boot_budget_stop_sends_no_http);
  RUN_TEST(test_probe_boot_ready_runs_the_sequence_after_the_preconditions);
  RUN_TEST(test_probe_boot_refuses_a_plausible_but_different_clock);
  RUN_TEST(test_probe_boot_accepts_an_already_correct_clock);
  RUN_TEST(test_failed_baseline_never_writes_a_userdata_header);
  RUN_TEST(test_baseline_only_does_not_complete_on_a_failed_r0);
  RUN_TEST(test_probe_sequence_baseline_only_sends_one_headerless_request);

  return UNITY_END();
}
