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

  // Human-readable description of the most recent failure ("" when successful).
  const std::string& lastError() const { return _lastError; }

  // Machine-readable outcome of the most recent exchange.
  at::Status lastStatus() const { return _lastStatus; }

  // True once an exchange ended in a timeout or an oversized response. From then
  // on the AT channel is treated as OUT OF SYNC: send() refuses to transmit
  // (at::Status::Desynchronized) and retries are stopped, so a late answer from
  // the previous command can never be read as a new result. Only a device
  // restart clears this latch.
  bool desynchronized() const { return _desynced; }

 private:
  // Performs one attempt. Returns true only on a terminal "OK".
  bool sendOnce(const char* command, std::string& response, uint32_t timeoutMs);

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
