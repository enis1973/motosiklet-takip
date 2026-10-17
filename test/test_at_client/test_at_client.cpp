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
//   * a clean terminal ERROR is still retried, but a TIMEOUT is not
//   * a late response from a previous command is never counted as success,
//     and if the line cannot be silenced the exchange stops with BusyLine
//   * a timeout or a response overflow LATCHES a desynchronised channel: the
//     automatic retry stops and the NEXT command is never transmitted, so a
//     stale "OK"/payload that arrives later can never be reported as a PASS
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cstdint>
#include <string>
#include <vector>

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
    fireScheduled();
    if (_alwaysBusy) {
      return 1;
    }
    return static_cast<int>(_rx.size() - _pos);
  }

  int read() override {
    g_now += kSimulatedMsPerByte;  // time passes while bytes are shifted out
    fireScheduled();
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
    if (_alwaysAnswer) {
      // The modem answers EVERY command with the same payload (used to exercise
      // the retry path on a clean terminal error).
      _rx += _alwaysAnswerPayload;
    }
    if (_endlessAfterWrite) {
      _alwaysBusy = true;
      _busyChar = _endlessChar;
    }
  }

  // Input that is already present when the client starts (a stale/late answer).
  void feed(const std::string& text) { _rx += text; }

  // A LATE answer: it only becomes readable once the simulated clock has moved
  // `delayMs` beyond the current time. This models a modem that answers a
  // timed-out command long after the timeout expired.
  void feedAfter(uint32_t delayMs, const std::string& text) {
    _scheduled.push_back({g_now + delayMs, text, false});
  }

  // Input the modem "answers" with, delivered when the command is written.
  void answerOnWrite(const std::string& text) {
    _deliverPayload = text;
    _deliverPending = true;
  }

  // The modem answers EVERY written command with the same payload.
  void alwaysAnswerOnWrite(const std::string& text) {
    _alwaysAnswer = true;
    _alwaysAnswerPayload = text;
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
  struct Scheduled {
    uint32_t atMs;
    std::string text;
    bool fired;
  };

  // Appends every scheduled text whose time has come (runs at most once each).
  void fireScheduled() {
    for (Scheduled& item : _scheduled) {
      if (!item.fired && g_now >= item.atMs) {
        _rx += item.text;
        item.fired = true;
      }
    }
  }

  std::string _rx;
  size_t _pos = 0;
  std::string _tx;

  bool _alwaysBusy = false;
  char _busyChar = 'X';

  bool _deliverPending = false;
  std::string _deliverPayload;

  bool _alwaysAnswer = false;
  std::string _alwaysAnswerPayload;

  bool _endlessAfterWrite = false;
  char _endlessChar = '\n';

  std::vector<Scheduled> _scheduled;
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

// Collects every line handed to AtClient::listen() into a vector.
void collectLine(void* context, const std::string& line) {
  static_cast<std::vector<std::string>*>(context)->push_back(line);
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
// Retry policy: a retry is for a CLEAN failure, never for a lost channel
// ===========================================================================
static void test_retry_count_255_retries_only_modem_errors_and_stops_at_the_cap() {
  MockStream stream;
  // A clean terminal error on EVERY attempt: the channel stays in sync, so the
  // retry loop runs -- but it can never loop forever.
  stream.alwaysAnswerOnWrite("+CME ERROR: 10\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  const bool ok = client.send("AT", response, 300, 255);

  TEST_ASSERT_FALSE(ok);
  TEST_ASSERT_EQUAL_INT((int)at::Status::ModemError, (int)client.lastStatus());
  // A clean terminal error is NOT a desynchronisation.
  TEST_ASSERT_FALSE(client.desynchronized());
  // 1 initial attempt + retryCap(8) = 9 transmissions, and then it stops.
  TEST_ASSERT_EQUAL_UINT32(9, (uint32_t)countOccurrences(stream.tx(), "AT\r\n"));
}

static void test_timeout_does_not_retry() {
  MockStream stream;  // never answers -> the first attempt times out

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  client.send("AT", response, 50, 5);

  TEST_ASSERT_EQUAL_INT((int)at::Status::Timeout, (int)client.lastStatus());
  // The automatic retry is blocked: exactly ONE transmission, never six.
  TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)countOccurrences(stream.tx(), "AT\r\n"));
  TEST_ASSERT_TRUE(client.desynchronized());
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

// ---------------------------------------------------------------------------
// Scheduled mock UART: the modem answers the FIRST command far too late.
//   1) the first command times out
//   2) the OLD answer (a bare "OK", or payload + "OK") arrives afterwards
//   3) the second command is NOT transmitted, and the stale answer can never
//      produce a PASS
// ---------------------------------------------------------------------------
static void test_timed_out_command_latches_desync_and_blocks_the_next_command() {
  MockStream stream;
  // Nothing arrives in time for the first command; a bare stale "OK" shows up
  // 1500 simulated ms later, i.e. long after the 200 ms timeout.
  stream.feedAfter(1500, "OK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  // (1) The first command times out -> the channel is latched out of sync.
  TEST_ASSERT_FALSE(client.send("AT+CGSN", response, 200, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Timeout, (int)client.lastStatus());
  TEST_ASSERT_TRUE(client.desynchronized());

  // (2) The stale answer only shows up now.
  mockDelay(1500);
  TEST_ASSERT_TRUE(stream.available() > 0);

  // (3) The second command must NOT be sent at all.
  const std::string txBefore = stream.tx();
  std::string second;
  TEST_ASSERT_FALSE(client.send("AT+CSQ", second, 500, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Desynchronized, (int)client.lastStatus());
  TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)(stream.tx().size() - txBefore.size()));
  TEST_ASSERT_TRUE(second.empty());
  // The stale "OK" is still unread: silence was never used as "proof" of sync.
  TEST_ASSERT_TRUE(stream.available() > 0);
}

static void test_stale_payload_and_ok_after_timeout_never_becomes_a_pass() {
  MockStream stream;
  // The old answer carries real-looking data plus a terminal OK.
  stream.feedAfter(1500, "+CGPSINFO: 4055.2626,N,02919.8673,E\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.send("AT+CGPSINFO", response, 200, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Timeout, (int)client.lastStatus());

  mockDelay(2000);

  std::string second;
  TEST_ASSERT_FALSE(client.send("AT+CGPSINFO", second, 500, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Desynchronized, (int)client.lastStatus());

  // The stale payload is never handed to the caller and never becomes a PASS.
  TEST_ASSERT_TRUE(response.find("4055.2626") == std::string::npos);
  TEST_ASSERT_TRUE(second.find("4055.2626") == std::string::npos);
  // Exactly one transmission: the second command was blocked, not sent.
  TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)countOccurrences(stream.tx(), "AT+CGPSINFO"));
}

static void test_response_overflow_latches_desync_and_blocks_further_commands() {
  MockStream stream;
  std::string many;
  for (int i = 0; i < 60; ++i) {
    many += "LINE";
    many += std::to_string(i);
    many += "\r\n";
  }
  stream.answerOnWrite(many);  // > maxResponseBytes -> overflow

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.send("ATI", response, 2000, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::ResponseOverflow, (int)client.lastStatus());
  TEST_ASSERT_TRUE(client.desynchronized());

  const std::string txBefore = stream.tx();
  std::string second;
  TEST_ASSERT_FALSE(client.send("AT", second, 200, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Desynchronized, (int)client.lastStatus());
  TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)(stream.tx().size() - txBefore.size()));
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

// ===========================================================================
// Unsolicited output: listen() and sendWhileBusy()
//
// listen() reads the NMEA-style stream without expecting a terminal result and
// must never latch a desync. sendWhileBusy() exists only to STOP such a stream,
// so it must transmit even though the silence guard would otherwise refuse.
// ===========================================================================
static void test_listen_collects_complete_unsolicited_lines() {
  MockStream stream;
  stream.feed("$GPGGA,1\r\n$GPGSV,2\r\n$GPRMC,3\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::vector<std::string> lines;

  const size_t n = client.listen(500, collectLine, &lines);

  TEST_ASSERT_EQUAL_UINT32(3, (uint32_t)n);
  TEST_ASSERT_EQUAL_STRING("$GPGGA,1", lines[0].c_str());
  TEST_ASSERT_EQUAL_STRING("$GPGSV,2", lines[1].c_str());
  TEST_ASSERT_EQUAL_STRING("$GPRMC,3", lines[2].c_str());
  // An unsolicited read is NOT a lost-sync condition.
  TEST_ASSERT_FALSE(client.desynchronized());
}

static void test_listen_is_bounded_and_does_not_latch_desync_on_silence() {
  MockStream stream;  // the modem stays silent

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::vector<std::string> lines;

  const size_t n = client.listen(200, collectLine, &lines);

  TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)n);
  TEST_ASSERT_TRUE(g_now >= 200);  // it really waited the window...
  TEST_ASSERT_TRUE(g_now < 1000);  // ...and then stopped (bounded, no hang)
  TEST_ASSERT_FALSE(client.desynchronized());
}

static void test_send_while_busy_transmits_even_on_a_busy_line() {
  MockStream stream;
  stream.permanentlyBusy('X');  // the silence guard would refuse this

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  client.sendWhileBusy("AT+CGNSSTST=0", response, 50);

  // The stop command was PUT ON THE WIRE despite the busy line.
  TEST_ASSERT_TRUE(stream.tx().find("AT+CGNSSTST=0") != std::string::npos);
  // A noisy line is expected here, so this must NOT latch a desync.
  TEST_ASSERT_FALSE(client.desynchronized());
}

static void test_send_while_busy_returns_ok_and_clears_error() {
  MockStream stream;
  stream.answerOnWrite("OK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_TRUE(client.sendWhileBusy("AT+CGNSSTST=0", response, 500));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Ok, (int)client.lastStatus());
  TEST_ASSERT_TRUE(client.lastError().empty());
  TEST_ASSERT_TRUE(stream.tx().find("AT+CGNSSTST=0") != std::string::npos);
}

static void test_begin_is_bounded_even_on_a_noisy_line() {
  MockStream stream;
  stream.permanentlyBusy('Y');

  AtClient client(stream, mockNow, mockDelay, testLimits());
  client.begin();  // must return: the flush is bounded by time
  TEST_ASSERT_TRUE(g_now < 5000);
}

// ===========================================================================
// Unsolicited single-line wait: waitForLine()
//
// waitForLine() is the bounded primitive the HTTP transport check uses to collect
// the +HTTPACTION URC. It must stop as soon as the awaited line arrives, time out
// boundedly when it never does, and never latch a desync.
// ===========================================================================
static void test_wait_for_line_returns_the_first_matching_line_early() {
  MockStream stream;
  stream.feed("+HTTPACTION: 0,200,1256\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string line;

  TEST_ASSERT_TRUE(client.waitForLine(5000, "+HTTPACTION:", line));
  TEST_ASSERT_EQUAL_STRING("+HTTPACTION: 0,200,1256", line.c_str());
  TEST_ASSERT_EQUAL_INT((int)at::Status::Ok, (int)client.lastStatus());
  // It stopped EARLY (well before the 5 s timeout) once the line was found.
  TEST_ASSERT_TRUE(g_now < 1000);
  TEST_ASSERT_FALSE(client.desynchronized());
}

static void test_wait_for_line_ignores_unrelated_lines_until_the_match() {
  MockStream stream;
  stream.feed("noise\r\n+HTTPACTION: 0,404,0\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string line;

  TEST_ASSERT_TRUE(client.waitForLine(5000, "+HTTPACTION:", line));
  TEST_ASSERT_EQUAL_STRING("+HTTPACTION: 0,404,0", line.c_str());
}

static void test_wait_for_line_times_out_bounded_and_does_not_latch_desync() {
  MockStream stream;  // the awaited URC never arrives
  stream.feed("something else\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string line;

  TEST_ASSERT_FALSE(client.waitForLine(300, "+HTTPACTION:", line));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Timeout, (int)client.lastStatus());
  TEST_ASSERT_TRUE(g_now >= 300);  // it really waited the window...
  TEST_ASSERT_TRUE(g_now < 2000);  // ...and then stopped (bounded, no hang)
  TEST_ASSERT_FALSE(client.desynchronized());
}

static void test_wait_for_line_rejects_empty_token() {
  MockStream stream;
  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string line;

  TEST_ASSERT_FALSE(client.waitForLine(1000, "", line));
  TEST_ASSERT_EQUAL_INT((int)at::Status::InvalidArgument, (int)client.lastStatus());
  TEST_ASSERT_TRUE(stream.tx().empty());
}

static void test_wait_for_line_on_desynced_channel_reads_nothing() {
  MockStream stream;
  std::string response;
  // Force a desync: the command times out, then a stale OK arrives later.
  stream.feedAfter(1000, "OK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  TEST_ASSERT_FALSE(client.send("AT+CGSN", response, 100, 0));
  TEST_ASSERT_TRUE(client.desynchronized());

  std::string line;
  TEST_ASSERT_FALSE(client.waitForLine(500, "+HTTPACTION:", line));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Desynchronized, (int)client.lastStatus());
  TEST_ASSERT_TRUE(line.empty());
}

static void test_gnss_ready_wait_timeout_does_not_desync_and_next_command_works() {
  MockStream stream;
  stream.feed("noise line\r\n");  // never the awaited READY URC

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string line;

  // A bounded wait for the GNSS "+CGNSSPWR: READY!" URC times out...
  TEST_ASSERT_FALSE(client.waitForLine(300, "+CGNSSPWR: READY!", line));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Timeout, (int)client.lastStatus());
  // ...but an unsolicited wait NEVER latches a desynchronised channel.
  TEST_ASSERT_FALSE(client.desynchronized());

  // A following command still goes out and succeeds: the READY wait did not
  // poison the channel, so the diagnostic can safely probe afterwards.
  stream.answerOnWrite("+CGPSINFO: ,,,,,,,,\r\nOK\r\n");
  std::string response;
  TEST_ASSERT_TRUE(client.send("AT+CGPSINFO", response, 1000, 0));
  TEST_ASSERT_TRUE(stream.tx().find("AT+CGPSINFO") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Bounded, explicit recovery from a latched desync (AtClient::tryResync).
// A single slow answer must not become a permanent stop, but recovery must be
// SAFE: it re-proves the link with a fixed "AT" and only accepts a CLEAN OK.
// ---------------------------------------------------------------------------
static void test_try_resync_recovers_after_a_timeout_and_allows_the_next_command() {
  MockStream stream;
  stream.feedAfter(1500, "OK\r\n");  // the OLD answer arrives after the timeout

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;
  TEST_ASSERT_FALSE(client.send("AT+CGSN", response, 200, 0));
  TEST_ASSERT_TRUE(client.desynchronized());

  // The stale answer is now pending. From here on every command answers OK.
  mockDelay(1500);
  stream.alwaysAnswerOnWrite("OK\r\n");

  // A bounded resync drains the stale answer and re-proves the link.
  TEST_ASSERT_TRUE(client.tryResync(300, 3));
  TEST_ASSERT_FALSE(client.desynchronized());

  // A normal command works again after a successful resync.
  std::string r2;
  TEST_ASSERT_TRUE(client.send("AT+CSQ", r2, 300, 0));
}

static void test_try_resync_rejects_a_stale_payload_and_stays_latched() {
  MockStream stream;
  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;
  TEST_ASSERT_FALSE(client.send("AT+CGPSINFO", response, 200, 0));
  TEST_ASSERT_TRUE(client.desynchronized());

  // The modem answers our resync "AT" with the LATE payload followed by its own
  // OK: that OK belongs to the OLD command, so sync is NOT proven.
  stream.alwaysAnswerOnWrite("+CGPSINFO: 4055.2626,N,02919.8673,E\r\nOK\r\n");
  TEST_ASSERT_FALSE(client.tryResync(300, 2));
  TEST_ASSERT_TRUE(client.desynchronized());

  // The stalled payload was never handed to a later command.
  std::string after;
  TEST_ASSERT_FALSE(client.send("AT+CSQ", after, 300, 0));
  TEST_ASSERT_TRUE(after.empty());
}

static void test_try_resync_is_bounded_when_the_modem_stays_silent() {
  MockStream stream;  // nothing ever answers
  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;
  TEST_ASSERT_FALSE(client.send("AT", response, 200, 0));
  TEST_ASSERT_TRUE(client.desynchronized());

  const uint32_t before = g_now;
  TEST_ASSERT_FALSE(client.tryResync(200, 2));
  TEST_ASSERT_TRUE(client.desynchronized());
  // Bounded: at most 2 attempts, each <= silenceMaxWait(1000) + timeout(200).
  TEST_ASSERT_TRUE((g_now - before) <= 2u * (1000u + 200u) + 400u);
  // Exactly the bounded "AT" attempts: 1 (initial) + 2 (resync).
  TEST_ASSERT_EQUAL_UINT32(3u, (uint32_t)countOccurrences(stream.tx(), "AT\r\n"));
}

// ===========================================================================
// Optional sensitive-command support: AtClient::sendSecret()
//
// The command MUST reach the UART byte for byte (that is the whole point), but
// the secret MUST NOT come back through response or lastError(). Every value
// below is SYNTHETIC -- no real credential exists in this file.
//
// The mock delivers input one byte per read(), so a line is always assembled
// from fragments; the tests below additionally cover an echo that is TRUNCATED
// (the modem stops mid-value), an echo that arrives in TWO PIECES, and an echo
// that dropped the command prefix altogether.
// ===========================================================================
namespace {

// The full command, its non-secret beginning (including the opening quote) and
// the synthetic secret value that must never be reported.
const char* const kSecretCmd =
    "AT+HTTPPARA=\"USERDATA\",\"Bearer TEST-ONLY-TOKEN-0123456789\"";
const char* const kSecretPrefix = "AT+HTTPPARA=\"USERDATA\",\"";
const char* const kSecretValue = "Bearer TEST-ONLY-TOKEN-0123456789";

// Fragments whose presence in a reported value would prove a leak.
const char* const kLeakMarkers[] = {"TEST-ONLY", "Bearer", "0123456789"};

void assertNoSecret(const std::string& text) {
  for (const char* marker : kLeakMarkers) {
    TEST_ASSERT_TRUE(text.find(marker) == std::string::npos);
  }
}

}  // namespace

static void test_sensitive_command_reaches_the_uart_but_is_not_reported() {
  MockStream stream;
  // Command echo is ON: the modem repeats the FULL command, secret included.
  stream.answerOnWrite(std::string(kSecretCmd) + "\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_TRUE(client.sendSecret(kSecretCmd, kSecretPrefix, response, 1000, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Ok, (int)client.lastStatus());

  // The REAL command -- secret included -- went out on the wire, unchanged.
  const std::string expectedTx = std::string(kSecretCmd) + "\r\n";
  TEST_ASSERT_EQUAL_STRING(expectedTx.c_str(), stream.tx().c_str());

  // ...but the reported response only keeps the non-secret prefix.
  TEST_ASSERT_TRUE(response.find(kSecretPrefix) != std::string::npos);
  TEST_ASSERT_TRUE(response.find("***") != std::string::npos);
  assertNoSecret(response);
  TEST_ASSERT_TRUE(client.lastError().empty());
  TEST_ASSERT_FALSE(client.desynchronized());

  // A later, ordinary command still works: the secret path changed nothing.
  stream.answerOnWrite("+CSQ: 22,0\r\nOK\r\n");
  std::string next;
  TEST_ASSERT_TRUE(client.send("AT+CSQ", next, 1000, 0));
  TEST_ASSERT_EQUAL_STRING("+CSQ: 22,0\n", next.c_str());
}

static void test_truncated_sensitive_echo_is_masked_by_the_prefix() {
  MockStream stream;
  // The echo STOPS in the middle of the secret (no closing quote, no tail).
  stream.answerOnWrite("AT+HTTPPARA=\"USERDATA\",\"Bearer TEST-ONL\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_TRUE(client.sendSecret(kSecretCmd, kSecretPrefix, response, 1000, 0));
  assertNoSecret(response);
  TEST_ASSERT_TRUE(response.find("***") != std::string::npos);
}

static void test_sensitive_echo_without_the_prefix_is_still_scrubbed() {
  MockStream stream;
  // A mangled echo: the command name is missing, only the argument remains.
  // The prefix rule cannot match, so the literal/fragment rule must catch it.
  stream.answerOnWrite("USERDATA,\"Bearer TEST-ONLY-TOKEN\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_TRUE(client.sendSecret(kSecretCmd, kSecretPrefix, response, 1000, 0));
  assertNoSecret(response);
}

static void test_fragmented_sensitive_echo_is_joined_and_masked() {
  MockStream stream;
  // The echo arrives in TWO PIECES ~100 ms apart (well after the command was
  // written), so the client must join the fragments into one line and mask the
  // whole tail -- a per-fragment match would miss the split value.
  stream.answerOnWrite("AT+HTTPPARA=\"USERDATA\",\"");
  stream.feedAfter(200, std::string(kSecretValue) + "\"\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_TRUE(client.sendSecret(kSecretCmd, kSecretPrefix, response, 2000, 0));
  assertNoSecret(response);
  TEST_ASSERT_TRUE(response.find("***") != std::string::npos);
}

static void test_sensitive_timeout_leaks_nothing_in_the_error() {
  MockStream stream;  // never answers

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.sendSecret(kSecretCmd, kSecretPrefix, response, 100, 2));
  TEST_ASSERT_EQUAL_INT((int)at::Status::Timeout, (int)client.lastStatus());
  TEST_ASSERT_TRUE(client.desynchronized());

  // Neither the returned response nor the printed error may carry the value.
  TEST_ASSERT_TRUE(response.empty());
  assertNoSecret(client.lastError());
  // A timeout does not retry: exactly one transmission, secret included.
  TEST_ASSERT_EQUAL_UINT32(1, (uint32_t)countOccurrences(stream.tx(), "AT+HTTPPARA"));
  TEST_ASSERT_TRUE(stream.tx().find(kSecretValue) != std::string::npos);
}

static void test_sensitive_modem_error_leaks_nothing() {
  MockStream stream;
  stream.answerOnWrite(std::string(kSecretCmd) + "\r\n+CME ERROR: 3\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  TEST_ASSERT_FALSE(client.sendSecret(kSecretCmd, kSecretPrefix, response, 1000, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::ModemError, (int)client.lastStatus());
  TEST_ASSERT_FALSE(client.desynchronized());

  assertNoSecret(response);
  assertNoSecret(client.lastError());
  TEST_ASSERT_TRUE(response.find("+CME ERROR: 3") != std::string::npos);
}

static void test_mismatched_secret_prefix_is_refused_and_nothing_is_sent() {
  MockStream stream;
  stream.answerOnWrite("OK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  // The declared prefix is NOT the beginning of the command: the shape would be
  // wrong, so the client must refuse instead of transmitting a value it cannot
  // scrub afterwards.
  TEST_ASSERT_FALSE(client.sendSecret(kSecretCmd, "AT+WRONG=\"", response, 500, 0));
  TEST_ASSERT_EQUAL_INT((int)at::Status::InvalidArgument, (int)client.lastStatus());
  TEST_ASSERT_TRUE(stream.tx().empty());
  TEST_ASSERT_TRUE(response.empty());
  assertNoSecret(client.lastError());
}

static void test_ordinary_command_still_reports_its_full_echo() {
  MockStream stream;
  stream.answerOnWrite("AT+CSQ\r\n+CSQ: 22,0\r\nOK\r\n");

  AtClient client(stream, mockNow, mockDelay, testLimits());
  std::string response;

  // No secret is declared, so nothing is masked: the default path is unchanged.
  TEST_ASSERT_TRUE(client.send("AT+CSQ", response, 1000, 0));
  TEST_ASSERT_EQUAL_STRING("AT+CSQ\n+CSQ: 22,0\n", response.c_str());
}

int main(int, char**) {
  UNITY_BEGIN();

  RUN_TEST(test_ok_response_is_detected_and_payload_collected);
  RUN_TEST(test_terminal_result_is_not_extended_by_trailing_data);
  RUN_TEST(test_terminal_error_is_reported_as_modem_error);
  RUN_TEST(test_timeout_is_enforced_while_data_streams_continuously);
  RUN_TEST(test_over_long_line_is_an_error_and_not_success);
  RUN_TEST(test_over_long_response_is_an_error_and_not_success);
  RUN_TEST(test_retry_count_255_retries_only_modem_errors_and_stops_at_the_cap);
  RUN_TEST(test_timeout_does_not_retry);
  RUN_TEST(test_timed_out_command_latches_desync_and_blocks_the_next_command);
  RUN_TEST(test_stale_payload_and_ok_after_timeout_never_becomes_a_pass);
  RUN_TEST(test_response_overflow_latches_desync_and_blocks_further_commands);
  RUN_TEST(test_stale_answer_is_drained_before_the_new_command);
  RUN_TEST(test_late_ok_is_not_counted_as_the_new_command_success);
  RUN_TEST(test_busy_line_stops_with_error_and_sends_nothing);
  RUN_TEST(test_busy_line_does_not_retry);
  RUN_TEST(test_empty_command_is_rejected);
  RUN_TEST(test_send_expect_contains_uses_the_ok_terminated_response);
  RUN_TEST(test_listen_collects_complete_unsolicited_lines);
  RUN_TEST(test_listen_is_bounded_and_does_not_latch_desync_on_silence);
  RUN_TEST(test_send_while_busy_transmits_even_on_a_busy_line);
  RUN_TEST(test_send_while_busy_returns_ok_and_clears_error);
  RUN_TEST(test_begin_is_bounded_even_on_a_noisy_line);

  RUN_TEST(test_wait_for_line_returns_the_first_matching_line_early);
  RUN_TEST(test_wait_for_line_ignores_unrelated_lines_until_the_match);
  RUN_TEST(test_wait_for_line_times_out_bounded_and_does_not_latch_desync);
  RUN_TEST(test_wait_for_line_rejects_empty_token);
  RUN_TEST(test_wait_for_line_on_desynced_channel_reads_nothing);
  RUN_TEST(test_gnss_ready_wait_timeout_does_not_desync_and_next_command_works);
  RUN_TEST(test_try_resync_recovers_after_a_timeout_and_allows_the_next_command);
  RUN_TEST(test_try_resync_rejects_a_stale_payload_and_stays_latched);
  RUN_TEST(test_try_resync_is_bounded_when_the_modem_stays_silent);

  RUN_TEST(test_sensitive_command_reaches_the_uart_but_is_not_reported);
  RUN_TEST(test_truncated_sensitive_echo_is_masked_by_the_prefix);
  RUN_TEST(test_sensitive_echo_without_the_prefix_is_still_scrubbed);
  RUN_TEST(test_fragmented_sensitive_echo_is_joined_and_masked);
  RUN_TEST(test_sensitive_timeout_leaks_nothing_in_the_error);
  RUN_TEST(test_sensitive_modem_error_leaks_nothing);
  RUN_TEST(test_mismatched_secret_prefix_is_refused_and_nothing_is_sent);
  RUN_TEST(test_ordinary_command_still_reports_its_full_echo);

  return UNITY_END();
}
