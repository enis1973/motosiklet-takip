#pragma once

#include <cstddef>
#include <cstdint>

// ---------------------------------------------------------------------------
// Hardware-independent AT channel abstractions.
//
// The AT client (src/at_client.h) talks to a `ByteStream` and reads time from
// an injected clock. Production code wires the real UART through the adapter in
// src/arduino_at_stream.h; the hardware-free tests in test/ wire an in-memory,
// scripted stream and a simulated clock.
//
// This header intentionally has NO Arduino dependency so it can be compiled and
// exercised on the host (see `pio test -e native`).
// ---------------------------------------------------------------------------

namespace at {

// Minimal byte-stream interface.
class ByteStream {
 public:
  virtual ~ByteStream() {}

  // Called once from the client's begin(). Default: nothing to do.
  virtual void begin() {}

  // Bytes currently available to read (0 when the line is idle).
  virtual int available() = 0;

  // Read one byte. Must return -1 when nothing is available.
  virtual int read() = 0;

  // Write exactly `len` bytes.
  virtual void write(const char* data, size_t len) = 0;
};

// Injectable clock so tests can advance time deterministically.
// `nowMs` must be a monotonic millisecond counter (32-bit wraparound is
// handled by the client with unsigned subtraction).
using NowFn = uint32_t (*)();
using DelayFn = void (*)(uint32_t ms);

// Hard limits. Every one of them turns an otherwise unbounded/dangerous
// situation into a bounded, reported error instead of a hang.
struct Limits {
  size_t maxLineBytes = 256;      // a single AT response line may not exceed this
  size_t maxResponseBytes = 1024; // the whole collected response may not exceed this
  uint32_t silenceMs = 300;       // required quiet window before a command is sent
  uint32_t silenceMaxWaitMs = 3000;  // give up acquiring silence after this
  uint8_t retryCap = 8;           // absolute cap on ADDITIONAL attempts
};

// Outcome of a single AT exchange.
enum class Status {
  Ok,               // terminal "OK" received
  ModemError,       // terminal ERROR / +CME ERROR / +CMS ERROR
  Timeout,          // no terminal result within the timeout
  LineOverflow,     // one response line exceeded Limits::maxLineBytes
  ResponseOverflow, // the collected response exceeded Limits::maxResponseBytes
  BusyLine,         // the line never went quiet (late/unsolicited data pending)
  InvalidArgument,  // bad call (null/empty command)
  Desynchronized,   // an earlier timeout/overflow lost sync: nothing was sent
};

// Stable, human-readable name of a status (used in error messages/tests).
const char* statusText(Status status);

}  // namespace at
