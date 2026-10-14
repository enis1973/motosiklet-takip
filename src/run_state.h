#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// ---------------------------------------------------------------------------
// PERSISTENT run state: the few facts that must survive a power cut so a silent
// outage can be EXPLAINED instead of guessed (Arduino-free, host-testable).
//
// What is kept (all coordinate-free, no URL, no IMEI, no secret):
//   * bootCount               - how many boots the device has seen;
//   * lastResetReason         - the platform reset-reason code (e.g. power-on,
//                               task watchdog, panic, software reset);
//   * lastGnssEpoch           - the time of the last SUCCESSFUL GNSS fix/UTC;
//   * lastHttpEpoch / status  - the time/status of the last ACCEPTED send;
//   * lastError               - the last ERROR CLASS (a short enum, not a text);
//   * firmware                - a SHORT build stamp (compile date/time only).
//
// WHY an enum and not a log: the device has NO persistent (flash) log, and a
// log that writes on every poll or stage would wear the flash and distort the
// very timing it is meant to explain. This record is therefore written ONLY on a
// SIGNIFICANT TRANSITION (boot, first fix, accepted send, error-class change)
// AND never more often than a bounded minimum gap (shouldWrite()).
//
// The storage backend (NVS / Preferences) lives in the device-only layer; this
// module only owns the record and its encoding, so both stay host-testable.
// ---------------------------------------------------------------------------

namespace runstate {

enum class ErrorClass {
  None,
  Gnss,        // no fix / readiness / GNSS-engine class failure
  Network,     // SIM / registration / attach / PDP / data-link class failure
  Http,        // the transport answered but the position was NOT accepted
  AtDesync,    // the AT channel lost sync (recovery attempted / exhausted)
  Storage,     // the persistent record itself could not be read or written
};

const char* errorClassText(ErrorClass c);
bool errorClassFromText(const std::string& text, ErrorClass& out);

struct Record {
  uint32_t bootCount = 0;
  int lastResetReason = -1;
  uint32_t lastGnssEpoch = 0;   // UTC; 0 = never observed
  uint32_t lastHttpEpoch = 0;   // UTC; 0 = never accepted
  int lastHttpStatus = -1;
  ErrorClass lastError = ErrorClass::None;
  char firmware[32] = {0};      // SHORT build stamp; never a path or a secret
};

// One line, key=value, ';'-separated. Never longer than kMaxEncodedLen.
std::string encode(const Record& r);

// Tolerant decode: unknown keys and malformed fields are IGNORED (the caller
// keeps its defaults) -- a truncated/corrupt record can never crash the boot.
bool decode(const std::string& text, Record& out);

// Bounded write rate: a write is allowed only when something CHANGED and at
// least `minGapMs` has passed since the previous write. `lastWriteMs == 0`
// means "nothing was written yet in this boot". `changed` is the caller's
// transition verdict.
bool shouldWrite(uint32_t nowMs, uint32_t lastWriteMs, bool changed,
                 uint32_t minGapMs);

// Replace anything that would break the single-line encoding (';', '=', CR, LF)
// with '_'. Applied to the firmware stamp by encode().
std::string sanitizeField(const std::string& text);

constexpr uint32_t kDefaultMinWriteGapMs = 60000;  // <= 1 write per minute
constexpr size_t kMaxEncodedLen = 175;

}  // namespace runstate
