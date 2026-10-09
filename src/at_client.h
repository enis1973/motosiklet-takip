#pragma once

#include <cstdint>
#include <string>

#include "at_stream.h"

// ---------------------------------------------------------------------------
// Bounded, hardware-independent AT command client for the A7670E.
//
// Design rules (all enforced in at_client.cpp):
//   * Every read loop is bounded by BOTH time and byte count, so a line that
//     streams data forever can still never hang the firmware.
//   * The timeout is absolute: it applies even while bytes keep arriving.
//   * A single response line and the total response size are capped; an
//     overflow is a reported error and is NEVER reported as success.
//   * The exchange ends at the FIRST terminal result (OK / ERROR / +CMx ERROR).
//   * The retry loop cannot overflow its counter (no uint8_t wraparound).
//   * Before every command the client requires a quiet line; if silence cannot
//     be reached it fails with BusyLine instead of mistaking a late response
//     from a previous command for this command's answer.
//   * A timeout or a response overflow means the channel may have LOST SYNC (the
//     modem can still emit the previous answer). The client then LATCHES a
//     desynchronised state: automatic retries stop and every later send() is
//     refused WITHOUT transmitting anything, until the device is restarted.
//   * A quiet line reduces the risk but is NOT proof of synchronisation, so
//     silence is never treated as the only guarantee that the channel is in sync.
//
// This is NOT an interactive AT console. Only a fixed, hard-coded set of
// commands is ever issued by the firmware.
// ---------------------------------------------------------------------------
class AtClient {
 public:
  AtClient(at::ByteStream& stream,
           at::NowFn now,
           at::DelayFn delayFn,
           const at::Limits& limits = at::Limits{});

  // Initialise the underlying transport and flush a bounded amount of stale
  // input. Never blocks indefinitely.
  void begin();

  // Send one command and wait up to `timeoutMs` for a terminal result.
  // Returns true only when the terminal result was "OK".
  // All complete response lines (including a terminal error line, excluding
  // the terminating "OK") are appended to `response`.
  // `retries` = number of ADDITIONAL attempts; it is clamped to Limits::retryCap.
  bool send(const char* command,
            std::string& response,
            uint32_t timeoutMs,
            uint8_t retries = 0);

  // Convenience helper: true when the OK-terminated response contains `token`.
  bool sendExpectContains(const char* command,
                          const char* token,
                          std::string& response,
                          uint32_t timeoutMs,
                          uint8_t retries = 0);

  // Callback invoked once per complete line read by listen().
  using LineFn = void (*)(void* context, const std::string& line);

  // Bounded read of UNSOLICITED output for up to `durationMs` (for example the
  // NMEA stream enabled by AT+CGNSSTST=1). Complete lines are handed to `onLine`
  // one at a time, so no unbounded buffer is needed; over-long lines are
  // dropped rather than grown. Returns the number of complete lines read.
  //
  // This NEVER latches the desynchronised state: an unsolicited stream is not a
  // lost-sync condition by itself. The caller MUST still stop the stream with
  // the matching AT command (see sendWhileBusy()).
  size_t listen(uint32_t durationMs, LineFn onLine, void* context);

  // Read UNSOLICITED output until a line containing `token` arrives or
  // `timeoutMs` elapses, whichever comes first. Bounded by time (and, per line,
  // by Limits::maxLineBytes); an over-long line is dropped rather than grown. On
  // a match the trimmed matching line is copied to `outLine` and true is
  // returned. This NEVER latches the desynchronised state (an unsolicited stream
  // is not a lost-sync condition by itself) and transmits nothing.
  bool waitForLine(uint32_t timeoutMs, const char* token, std::string& outLine);

  // Transmit `command` WITHOUT requiring a quiet line and read until a terminal
  // result or `timeoutMs`. This exists ONLY to STOP an unsolicited stream that
  // keeps the line busy by design (AT+CGNSSTST=0): the normal silence guard
  // would otherwise refuse to transmit, and the stream could never be stopped.
  // A timeout/overflow here is reported but does NOT latch desync, because a
  // purposefully noisy line is expected; the caller must send nothing it cannot
  // attribute afterwards. Returns true only on a terminal "OK".
  bool sendWhileBusy(const char* command, std::string& response, uint32_t timeoutMs);

  // Downloads a payload that uses the module's ">" prompt flow (AT+CCERTDOWN).
  // Sends `command`, waits up to `promptTimeoutMs` for the '>' prompt, then
  // writes EXACTLY `len` bytes and waits up to `resultTimeoutMs` for the
  // terminal result. Returns true only on a terminal "OK".
  //
  // Safety: at most `len` bytes are ever transmitted; a missing prompt latches
  // the desynchronised state (nothing is transmitted afterwards), because the
  // module may be silently waiting for data that would desynchronise the link.
  bool sendDataAfterPrompt(const char* command,
                           const uint8_t* data,
                           size_t len,
                           std::string& response,
                           uint32_t promptTimeoutMs,
                           uint32_t resultTimeoutMs);

  // Human-readable description of the most recent failure ("" when successful).
  const std::string& lastError() const { return _lastError; }

  // Machine-readable outcome of the most recent exchange.
  at::Status lastStatus() const { return _lastStatus; }

  // True once an exchange ended in a timeout or an oversized response. From then
  // on the AT channel is treated as OUT OF SYNC: send() refuses to transmit
  // (at::Status::Desynchronized) and retries are stopped, so a late answer from
  // the previous command can never be read as a new result.
  bool desynchronized() const { return _desynced; }

  // Bounded, EXPLICIT recovery from a latched desynchronised state. A single
  // slow/delayed answer (for example one AT+CGPSINFO poll while the GNSS engine
  // is busy) must not force a permanent stop, so a caller may make a bounded
  // attempt to RE-PROVE the link before giving up:
  //   * it first drains stale input (bounded by Limits::silenceMaxWaitMs);
  //   * it transmits ONLY the fixed command "AT" -- never data or coordinates;
  //   * success requires a CLEAN terminal "OK": the answer must carry no payload
  //     line other than an echo of "AT" itself. A late answer from the previous
  //     command (e.g. a delayed "+CGPSINFO: ... OK") is therefore NOT accepted as
  //     proof of synchronisation and the latch STAYS set;
  //   * it is bounded by `timeoutMs` per attempt and `tries` attempts (clamped to
  //     Limits::retryCap + 1), so it can never run forever;
  //   * on success the latch is cleared (later send() work again); otherwise
  //     every later send() is still refused and NOTHING is transmitted.
  // Returns false immediately when the channel is NOT currently desynchronised.
  bool tryResync(uint32_t timeoutMs, uint8_t tries);

 private:
  // Performs one attempt. Returns true only on a terminal "OK".
  bool sendOnce(const char* command, std::string& response, uint32_t timeoutMs);

  // Reads a bounded response until the FIRST terminal result, a timeout or an
  // overflow. On "OK"/terminal-error `response` holds the complete lines
  // (excluding the terminating OK); on overflow it is cleared. Sets no status,
  // so both sendOnce() and sendWhileBusy() can shape the outcome themselves.
  at::Status readResponse(std::string& response, uint32_t timeoutMs);

  // Drains input until the line has been quiet for Limits::silenceMs, but at
  // most Limits::silenceMaxWaitMs in total. Returns false when silence could
  // not be reached (a possibly late/unsolicited stream is still active).
  bool waitForSilence();

  at::ByteStream& _stream;
  at::NowFn _now;
  at::DelayFn _delay;
  at::Limits _limits;
  std::string _lastError;
  at::Status _lastStatus = at::Status::Ok;

  // Latched when an exchange ended in a timeout or an oversized response; once
  // set, no further command is transmitted on this channel.
  bool _desynced = false;
};
