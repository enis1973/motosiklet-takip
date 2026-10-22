// ---------------------------------------------------------------------------
// Hardware-free tests for src/health_credentials.cpp (runtime device credential).
//
// Run with:  pio test -e native -f test_health_credentials
//
// These encode the device-side contract:
//   * the credential is obtained READ-ONLY through the injected store and is
//     never written back (the store has no write path at all);
//   * a missing namespace, a missing key, an empty value, an over-long value and
//     any header-injection attempt all FAIL the provider;
//   * a failing provider makes the health transport transmit ZERO AT bytes and
//     never reach the transport seam;
//   * `why` never carries the value (not even a prefix).
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cstdint>
#include <string>

#include "at_client.h"
#include "at_stream.h"
#include "health_credentials.h"
#include "health_report.h"
#include "health_send.h"

namespace {

const std::string kCred = "synthetic-cred-1";

uint32_t g_now = 0;
uint32_t mockNow() { return g_now; }
void mockDelay(uint32_t ms) { g_now += ms; }

at::Limits testLimits() {
  at::Limits limits;
  limits.maxLineBytes = 128;
  limits.maxResponseBytes = 512;
  limits.silenceMs = 1;
  limits.silenceMaxWaitMs = 10;
  limits.retryCap = 2;
  return limits;
}

// FAKE store: the read-only seam. It records how it was used, and exposes no
// way to write, so a write can only happen if the module were misdesigned.
class FakeStore : public healthcred::Store {
 public:
  explicit FakeStore(std::string value = kCred, bool openOk = true,
                     bool readOk = true)
      : value_(value), openOk_(openOk), readOk_(readOk) {}

  bool openReadOnly() override {
    ++opens;
    return openOk_;
  }
  bool read(std::string& out) override {
    ++reads;
    if (!readOk_) {
      return false;
    }
    out = value_;
    return true;
  }
  void close() override { ++closes; }

  const std::string& value() const { return value_; }

  int opens = 0;
  int reads = 0;
  int closes = 0;

 private:
  std::string value_;
  bool openOk_;
  bool readOk_;
};

// Counts every byte the AT client writes: the ZERO-BYTE assertion.
class CountingStream : public at::ByteStream {
 public:
  void begin() override {}
  int available() override { return 0; }
  int read() override { return -1; }
  void write(const char* data, size_t len) override {
    written += len;
    lastWrite.assign(data, len);
  }

  size_t written = 0;
  std::string lastWrite;
};

healthreport::Snapshot testSnapshot() {
  healthreport::Snapshot s;
  s.id = "tuareg660-01";
  s.firmware = "Test 01 2026";
  return s;
}

healthsend::Plan testPlan() {
  healthsend::Plan p;
  p.enabled = true;
  p.url = "https://example.test/health";
  p.allowedHost = "example.test";
  p.allowedPort = 443;
  p.commandTimeoutMs = 100;
  p.urcTimeoutMs = 100;
  return p;
}

bool g_transportCalled = false;
std::string g_transportUrl;

void fakeTransport(const std::string& url, healthsend::Result& out, void*) {
  g_transportCalled = true;
  g_transportUrl = url;
  out.handshakeOk = true;
  out.prepared = true;
  out.actionAttempted = true;
  out.parsed = true;
  out.status = 200;
}

size_t runWithProvider(healthcred::Store* store, healthsend::Result& out) {
  CountingStream stream;
  AtClient client(stream, mockNow, mockDelay, testLimits());
  healthsend::Plan p = testPlan();
  p.credentialProvider = &healthcred::provideFn;
  p.credentialCtx = store;
  g_transportCalled = false;
  g_transportUrl.clear();
  healthsend::sendWithTransport(client, p, testSnapshot(), out, fakeTransport,
                                nullptr, nullptr, nullptr);
  return stream.written;
}

}  // namespace

void setUp(void) {
  g_now = 0;
  g_transportCalled = false;
  g_transportUrl.clear();
}

void tearDown(void) {}

// --- read-only success path -------------------------------------------------
void test_valid_credential_is_returned_and_nothing_is_written(void) {
  FakeStore store(kCred);
  std::string out;
  std::string why;
  TEST_ASSERT_TRUE(healthcred::provide(store, out, why));
  TEST_ASSERT_EQUAL_STRING(kCred.c_str(), out.c_str());
  TEST_ASSERT_EQUAL_STRING("", why.c_str());
  TEST_ASSERT_EQUAL_INT(1, store.opens);
  TEST_ASSERT_EQUAL_INT(1, store.reads);
  TEST_ASSERT_EQUAL_INT(1, store.closes);
  // the stored value is untouched: the seam is read-only
  TEST_ASSERT_EQUAL_STRING(kCred.c_str(), store.value().c_str());
}

// --- failure modes ---------------------------------------------------------
void test_missing_namespace_fails_and_reads_nothing(void) {
  FakeStore store(kCred, /*openOk=*/false);
  std::string out = "stale-value";
  std::string why;
  TEST_ASSERT_FALSE(healthcred::provide(store, out, why));
  TEST_ASSERT_EQUAL_STRING("", out.c_str());  // never leaves a stale value
  TEST_ASSERT_NOT_EQUAL(std::string::npos, why.find("not readable"));
  TEST_ASSERT_EQUAL_INT(1, store.opens);
  TEST_ASSERT_EQUAL_INT(0, store.reads);   // no read without a handle
  TEST_ASSERT_EQUAL_INT(0, store.closes);  // nothing to close
}

void test_missing_key_fails_and_closes_the_handle(void) {
  FakeStore store(kCred, /*openOk=*/true, /*readOk=*/false);
  std::string out;
  std::string why;
  TEST_ASSERT_FALSE(healthcred::provide(store, out, why));
  TEST_ASSERT_EQUAL_STRING("", out.c_str());
  TEST_ASSERT_NOT_EQUAL(std::string::npos, why.find("missing"));
  TEST_ASSERT_EQUAL_INT(1, store.closes);
}

void test_empty_value_is_rejected(void) {
  FakeStore store("");
  std::string out;
  std::string why;
  TEST_ASSERT_FALSE(healthcred::provide(store, out, why));
  TEST_ASSERT_EQUAL_STRING("", out.c_str());
  TEST_ASSERT_NOT_EQUAL(std::string::npos, why.find("empty"));
}

void test_over_long_value_is_rejected(void) {
  FakeStore store(std::string(healthcred::kMaxCredentialLen + 1, 'a'));
  std::string out;
  std::string why;
  TEST_ASSERT_FALSE(healthcred::provide(store, out, why));
  TEST_ASSERT_NOT_EQUAL(std::string::npos, why.find("too long"));
  TEST_ASSERT_EQUAL_INT(1, store.closes);
}

void test_exactly_max_length_is_accepted(void) {
  const std::string value(healthcred::kMaxCredentialLen, 'a');
  FakeStore store(value);
  std::string out;
  std::string why;
  TEST_ASSERT_TRUE(healthcred::provide(store, out, why));
  TEST_ASSERT_EQUAL_UINT32(static_cast<uint32_t>(healthcred::kMaxCredentialLen),
                           static_cast<uint32_t>(out.size()));
}

// --- header injection / malformed values ------------------------------------
void test_header_injection_values_are_rejected(void) {
  const char* bad[] = {
      "abc\r\nX-Admin: 1",  // CRLF header injection
      "abc\nX-Admin: 1",    // LF only
      "abc\rY: 2",          // bare CR
      "abc def",            // space inside the value
      " abc",               // leading space
      "abc\"",              // quote would break the header formatting
      "abc\\",              // backslash
      "\tabc",              // tab
      "abc\x7f",            // DEL
      "abc\x80",            // non-ASCII byte
  };
  for (const char* v : bad) {
    FakeStore store(v);
    std::string out;
    std::string why;
    TEST_ASSERT_FALSE(healthcred::provide(store, out, why));
    TEST_ASSERT_EQUAL_STRING("", out.c_str());
    TEST_ASSERT_NOT_EQUAL(std::string::npos, why.find("forbidden character"));
    TEST_ASSERT_EQUAL_INT(1, store.closes);
  }
}

void test_reason_never_contains_the_value(void) {
  const char* bad[] = {"", "abc def", "abc\r\nX: 1", "abc\"", "abc\\"};
  for (const char* v : bad) {
    FakeStore store(v);
    std::string out;
    std::string why;
    TEST_ASSERT_FALSE(healthcred::provide(store, out, why));
    if (v[0] != '\0') {
      TEST_ASSERT_EQUAL(std::string::npos, why.find(std::string(v).substr(0, 3)));
    }
  }
}

// --- CredentialFn compatibility --------------------------------------------
void test_provide_fn_matches_the_healthsend_contract(void) {
  FakeStore store(kCred);
  // Compiles ONLY if the signature is exactly healthsend::CredentialFn.
  healthsend::CredentialFn fn = &healthcred::provideFn;
  healthsend::Plan plan;
  plan.credentialProvider = fn;
  plan.credentialCtx = &store;

  std::string out;
  std::string why;
  TEST_ASSERT_TRUE(plan.credentialProvider(out, why, plan.credentialCtx));
  TEST_ASSERT_EQUAL_STRING(kCred.c_str(), out.c_str());
}

void test_provide_fn_without_a_store_fails_closed(void) {
  std::string out = "stale";
  std::string why;
  TEST_ASSERT_FALSE(healthcred::provideFn(out, why, nullptr));
  TEST_ASSERT_EQUAL_STRING("", out.c_str());
  TEST_ASSERT_NOT_EQUAL(std::string::npos, why.find("not wired"));
}

// --- transport gate: ZERO AT bytes -----------------------------------------
void test_missing_credential_transmits_zero_at_bytes(void) {
  FakeStore store(kCred, /*openOk=*/false);  // namespace absent
  healthsend::Result out;
  const size_t written = runWithProvider(&store, out);

  TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(written));  // not one AT byte
  TEST_ASSERT_FALSE(g_transportCalled);       // transport seam never reached
  TEST_ASSERT_TRUE(out.ran);
  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Blocked);
  TEST_ASSERT_FALSE(out.actionAttempted);
  TEST_ASSERT_FALSE(out.prepared);
  TEST_ASSERT_NOT_EQUAL(std::string::npos, out.reason.find("credential"));
}

void test_invalid_credential_transmits_zero_at_bytes(void) {
  FakeStore store("abc\r\nX-Admin: 1");  // header injection attempt
  healthsend::Result out;
  const size_t written = runWithProvider(&store, out);

  TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(written));
  TEST_ASSERT_FALSE(g_transportCalled);
  TEST_ASSERT_TRUE(out.outcome == healthsend::Outcome::Blocked);
}

void test_valid_credential_passes_the_gate_and_never_enters_the_url(void) {
  FakeStore store(kCred);
  healthsend::Result out;
  const size_t written = runWithProvider(&store, out);

  TEST_ASSERT_TRUE(g_transportCalled);   // the gate was passed
  // the FAKE transport wrote no AT bytes
  TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(written));
  TEST_ASSERT_TRUE(out.actionAttempted);
  // the credential is a HEADER value: it must not appear in the URL/query
  TEST_ASSERT_EQUAL(std::string::npos, g_transportUrl.find(kCred));
  TEST_ASSERT_NOT_EQUAL(std::string::npos, g_transportUrl.find("/health?"));
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_valid_credential_is_returned_and_nothing_is_written);
  RUN_TEST(test_missing_namespace_fails_and_reads_nothing);
  RUN_TEST(test_missing_key_fails_and_closes_the_handle);
  RUN_TEST(test_empty_value_is_rejected);
  RUN_TEST(test_over_long_value_is_rejected);
  RUN_TEST(test_exactly_max_length_is_accepted);
  RUN_TEST(test_header_injection_values_are_rejected);
  RUN_TEST(test_reason_never_contains_the_value);
  RUN_TEST(test_provide_fn_matches_the_healthsend_contract);
  RUN_TEST(test_provide_fn_without_a_store_fails_closed);
  RUN_TEST(test_missing_credential_transmits_zero_at_bytes);
  RUN_TEST(test_invalid_credential_transmits_zero_at_bytes);
  RUN_TEST(test_valid_credential_passes_the_gate_and_never_enters_the_url);
  return UNITY_END();
}
