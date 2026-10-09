#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// Pure, hardware-free scheduling/freshness policy for continuous tracking.
//
// The continuous tracker (src/tracker.*) must send AT MOST ONE fresh position
// every 60 seconds and must judge a fix's freshness against the CURRENT
// reference clock -- never against a single startup epoch. All of the arithmetic
// that decides this (and which is easy to get wrong) lives here so it can be
// exercised exhaustively on the host with `pio test -e native`:
//
//   * wraparound-safe elapsed time (millis() is a 32-bit counter that wraps);
//   * projecting the current UTC from a reference epoch without a wall clock;
//   * classifying a fix as fresh / stale / future / no-time / no-reference;
//   * the 60-second send gate;
//   * an increasing, CAPPED retry backoff (network failures);
//   * clipping a sleep to a hard cap (every wait stays bounded).
//
// Nothing here talks to the modem, reads a clock, allocates or logs.
// ---------------------------------------------------------------------------

namespace trackpolicy {

// Freshness of a fix relative to a current reference "now" (seconds).
enum class FixFreshness {
  Fresh,        // within [now - maxAgeSec, now + futureTolSec]
  Stale,        // older than now - maxAgeSec
  Future,       // more than futureTolSec ahead of now
  NoFixTime,    // the fix carries no valid UTC (fixEpoch == 0)
  NoReference,  // no trusted reference is available yet (nowEpoch == 0)
};

struct Cadence {
  uint32_t sendIntervalSec = 60;  // at most one send per this many seconds
  uint32_t maxFixAgeSec = 900;    // a fix older than this (vs NOW) is rejected
  uint32_t futureTolSec = 30;     // a small forward skew is tolerated
};

// Wraparound-safe elapsed milliseconds: `nowMs - sinceMs` in unsigned 32-bit
// arithmetic, so a millis() overflow between the two readings is correct.
uint32_t elapsedMs(uint32_t nowMs, uint32_t sinceMs);

// Project the current UTC (seconds) from a reference epoch captured at `baseMs`.
// Uses elapsedMs(), so it stays correct across a millis() overflow. Returns
// `baseEpoch` when baseEpoch == 0 (no reference).
uint32_t projectEpoch(uint32_t baseEpoch, uint32_t baseMs, uint32_t nowMs);

// Classify a fix epoch against the CURRENT reference nowEpoch.
FixFreshness classifyFix(uint32_t fixEpoch, uint32_t nowEpoch,
                         const Cadence& cadence);

// True only for FixFreshness::Fresh.
bool isFresh(FixFreshness f);

// The 60-second gate. When nothing has been sent yet it is always allowed;
// otherwise at least `sendIntervalSec` seconds must have elapsed since the last
// send (wraparound-safe). A zero interval means "always allowed".
bool sendAllowed(uint32_t nowMs, uint32_t lastSendMs, bool hasSent,
                 uint32_t sendIntervalSec);

// Milliseconds until the next send is allowed (0 when it is due now), clipped to
// `capMs` so the caller never sleeps unbounded.
uint32_t timeUntilNextSendMs(uint32_t nowMs, uint32_t lastSendMs, bool hasSent,
                             uint32_t sendIntervalSec, uint32_t capMs);

// Increasing, capped backoff: attempt 0 -> baseMs; every further attempt doubles
// the delay until it saturates at capMs. Never overflows.
uint32_t backoffMs(uint32_t baseMs, uint32_t capMs, uint8_t attempt);

// Clip a requested wait to a hard cap (capMs == 0 -> 0).
uint32_t clipWait(uint32_t wantMs, uint32_t capMs);

}  // namespace trackpolicy
