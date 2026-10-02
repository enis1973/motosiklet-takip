// ---------------------------------------------------------------------------
// Hardware-free tests for src/at_client.cpp.
//
// Run with:  pio test -e native
//
// The AT client is exercised through an in-memory, scripted byte stream and a
// simulated clock, so every scenario from the review can be reproduced without
// a modem:
//   * continuous data must NOT extend the timeout
//   * an over-long line is an explicit error, never a success
//   * an over-long total response is an explicit error
//   * the exchange ends at the FIRST terminal result
//   * a uint8_t retry count of 255 cannot loop forever
//   * a late response from a previous command is never counted as success,
//     and if the line cannot be silenced the exchange stops with BusyLine
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cstdint>
#include <string>

#include "at_client.h"
#include "at_stream.h"

namespace {

// --- Simulated time --------------------------------------------------------
// One simulated millisecond per transmitted/received byte, plus whatever the
// client explicitly waits for. This models a real UART closely enough that a
// "continuous stream" test really does advance the clock.
uint32_t g_now = 0;

uint32_t mockNow() { return g_now; }
void mockDelay(uint32_t ms) { g_now += ms; }

constexpr uint32_t kSimulatedMsPerByte = 1;

// --- Scripted stream -------------------------------------------------------
class MockStream : public at::ByteStream {
 public:
  void begin() override {}

  int available() override {
    if (_alwaysBusy) {
      return 1;
    }
    return static_cast<int>(_rx.size() - _pos);
  }

  int read() override {
    g_now += kSimulatedMsPerByte;  // time passes while bytes are shifted out
    if (_alwaysBusy) {
      return static_cast<unsigned char>(_busyChar);
    }
    if (_pos >= _rx.size()) {
      return -1;
    }
    return static_cast<unsigned char>(_rx[_pos++]);
  }

  void write(const char* data, size_t len) override {
    _tx.append(data, len);
    if (_deliverPending) {
      _rx += _deliverPayload;
      _deliverPending = false;
    }
    if (_endlessAfterWrite) {
      _alwaysBusy = true;
      _busyChar = _endlessChar;
    }
  }

  // Input that is already present when the client starts (a stale/late answer).
  void feed(const std::string& text) { _rx += text; }

  // Input the modem "answers" with, delivered when the command is written.
  void answerOnWrite(const std::string& text) {
    _deliverPayload = text;
    _deliverPending = true;
  }

  // Stream `c` forever from the moment the command is written.
  void endlessAfterWrite(char c) {
    _endlessAfterWrite = true;
    _endlessChar = c;
  }

  // A line that is busy from the very first moment (silence can never be
  // proven).
  void permanentlyBusy(char c) {
    _alwaysBusy = true;
    _busyChar = c;
  }

  const std::string& tx() const { return _tx; }

 private:
  std::string _rx;
  size_t _pos = 0;
  std::string _tx;

  bool _alwaysBusy = false;
  char _busyChar = 'X';

  bool _deliverPending = false;
  std::string _deliverPayload;

  bool _endlessAfterWrite = false;
  char _endlessChar = '\n';
};

at::Limits testLimits() {
  at::Limits limits;
  limits.maxLineBytes = 64;
  limits.maxResponseBytes = 256;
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

}  // namespace

void setUp(void) { g_now = 0; }
void tearDown(void) {}

// ===========================================================================
// Normal exchanges
// ===========================================================================
static void test_ok_response_is_detected_and_payload_collected() {
  MockStream stream;
  stream.answerOnWrite("+CSQ: 22,0\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_TRUE(client.send("AT+CSQ", response, 1000, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Ok, (int)client.lastStatus());
  TEST_ASSERT_EQUAL_STRING("+CSQ: 22,0\n", response.c_str());
  TEST_ASSERT_EQUAL_STRING("AT+CSQ\r\n", stream.tx().c_str());
  TEST_ASSERT_TRUE(client.lastError().empty());
}

static void test_terminal_result_is_not_extended_by_trailing_data() {
  MockStream stream;
  // Data after the first terminal OK must be ignored completely.
  stream.answerOnWrite("INFO\r\nOK\r\nNET\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_TRUE(client.send("ATI", response, 1000, 0));
  TEST_ASSERT_EQUAL_STRING("INFO\n", response.c_str());
}

static void test_terminal_error_is_reported_as_modem_error() {
  MockStream stream;
  stream.answerOnWrite("+CME ERROR: 10\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.send("AT+CPIN?", response, 1000, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::ModemError, (int)client.lastStatus());
  TEST_ASSERT_TRUE(response.find("+CME ERROR: 10") != std::string::npos);
}

// ===========================================================================
// Timeout under continuous data
// ===========================================================================
static void test_timeout_is_enforced_while_data_streams_continuously() {
  MockStream stream;
  // Endless empty lines: data keeps arriving forever but no terminal result
  // ever appears. The client must still stop at the timeout.
  stream.endlessAfterWrite('\n');

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.send("AT+CGPSINFO", response, 300, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Timeout, (int)client.lastStatus());
  // It really did stop: simulated time is bounded well below an infinite run.
  TEST_ASSERT_TRUE(g_now < 5000);
}

// ===========================================================================
// Size limits
// ===========================================================================
static void test_over_long_line_is_an_error_and_not_success() {
  MockStream stream;
  stream.endlessAfterWrite('A');  // one single line that never terminates

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.send("ATI", response, 5000, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::LineOverflow, (int)client.lastStatus());
  TEST_ASSERT_TRUE(response.empty());  // the partial answer is discarded
  TEST_ASSERT_TRUE(client.lastError().find("line") != std::string::npos);
}

static void test_over_long_response_is_an_error_and_not_success() {
  MockStream stream;
  std::string many;
  for (int i = 0; i < 60; ++i) {
    many += "LINE";
    many += std::to_string(i);
    many += "\r\n";
  }
  stream.answerOnWrite(many);  // ~480 bytes > maxResponseBytes (256)

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.send("ATI", response, 2000, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::ResponseOverflow, (int)client.lastStatus());
  TEST_ASSERT_TRUE(response.empty());
}

// ===========================================================================
// Retry counter safety
// ===========================================================================
static void test_retry_count_255_cannot_loop_forever() {
  MockStream stream;  // never answers

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  const bool ok = client.send("AT", response, 20, 255);

  TEST_ASSERT_FALSE(ok);
  // 1 initial attempt + retryCap(8) = 9 transmissions, and then it stops.
  TEST_ASSERT_EQUAL_UINT32(9, (uint32_t)countOccurrences(stream.tx(), "AT\r\n"));
}

static void test_retry_count_is_bounded_by_the_cap() {
  MockStream stream;

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  client.send("AT", response, 20, 50);
  TEST_ASSERT_TRUE(countOccurrences(stream.tx(), "AT\r\n") <= 9);
}

// ===========================================================================
// Late / stale responses
// ===========================================================================
static void test_stale_answer_is_drained_before_the_new_command() {
  MockStream stream;
  // A delayed answer left over from the previous command.
  stream.feed("+CGPSINFO: 9999.9999,N,9999.9999,E\r\nOK\r\n");
  stream.answerOnWrite("+CGPSINFO: 4055.2626,N,02919.8673,E\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_TRUE(client.send("AT+CGPSINFO", response, 500, 0));
  // The leftover must not appear, and the fresh answer must.
  TEST_ASSERT_TRUE(response.find("9999.9999") == std::string::npos);
  TEST_ASSERT_TRUE(response.find("4055.2626") != std::string::npos);
}

static void test_late_ok_is_not_counted_as_the_new_command_success() {
  MockStream stream;
  stream.feed("OK\r\n");  // terminal OK that belongs to a previous command
  // The modem stays silent for the new command.

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.send("AT+CGSN", response, 200, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Timeout, (int)client.lastStatus());
}

static void test_busy_line_stops_with_error_and_sends_nothing() {
  MockStream stream;
  stream.permanentlyBusy('X');  // silence can never be proven

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.send("AT", response, 100, 3));
  TEST_ASSERT_EQUAL_INT((int)at::Status::BusyLine, (int)client.lastStatus());
  // The command was never transmitted: no unverifiable exchange was started.
  TEST_ASSERT_TRUE(stream.tx().empty());
  // And it did not retry (a non-recoverable state).
  TEST_ASSERT_TRUE(client.lastError().find("quiet") != std::string::npos);
}

static void test_busy_line_does_not_retry() {
  MockStream stream;
  stream.permanentlyBusy('X');

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  client.send("AT", response, 100, 5);
  TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)stream.tx().size());
}

// ===========================================================================
// Guard rails
// ===========================================================================
static void test_empty_command_is_rejected() {
  MockStream stream;
  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.send("", response, 100, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::InvalidArgument, (int)client.lastStatus());
  TEST_ASSERT_TRUE(stream.tx().empty());
}

static void test_send_expect_contains_uses_the_ok_terminated_response() {
  MockStream stream;
  stream.answerOnWrite("+CGNSSPWR: READY!\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_TRUE(client.sendExpectContains("AT+CGNSSPWR=1", "READY", response, 500, 0));
  TEST_ASSERT_TRUE(response.find("READY") != std::string::npos);
}

static void test_begin_is_bounded_even_on_a_noisy_line() {
  MockStream stream;
  stream.permanentlyBusy('Y');

  AtClient client(stream, mockNow, mockDelay, testLimits());
  client.begin();  // must return: the flush is bounded by time
  TEST_ASSERT_TRUE(g_now < 5000);
}

int main(int, char**) {
  UNITY_BEGIN();

  RUN_TEST(test_ok_response_is_detected_and_payload_collected);
  RUN_TEST(test_terminal_result_is_not_extended_by_trailing_data);
  RUN_TEST(test_terminal_error_is_reported_as_modem_error);
  RUN_TEST(test_timeout_is_enforced_while_data_streams_continuously);
  RUN_TEST(test_over_long_line_is_an_error_and_not_success);
  RUN_TEST(test_over_long_response_is_an_error_and_not_success);
  RUN_TEST(test_retry_count_255_cannot_loop_forever);
  RUN_TEST(test_retry_count_is_bounded_by_the_cap);
  RUN_TEST(test_stale_answer_is_drained_before_the_new_command);
  RUN_TEST(test_late_ok_is_not_counted_as_the_new_command_success);
  RUN_TEST(test_busy_line_stops_with_error_and_sends_nothing);
  RUN_TEST(test_busy_line_does_not_retry);
  RUN_TEST(test_empty_command_is_rejected);
  RUN_TEST(test_send_expect_contains_uses_the_ok_terminated_response);
  RUN_TEST(test_begin_is_bounded_even_on_a_noisy_line);

  return UNITY_END();
}
