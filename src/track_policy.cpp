#include "track_policy.h"

// ---------------------------------------------------------------------------
// Implementation notes (see the rules in track_policy.h). Everything here is a
// pure function of its arguments so it is fully host-testable.
// ---------------------------------------------------------------------------

namespace trackpolicy {

uint32_t elapsedMs(uint32_t nowMs, uint32_t sinceMs) {
  // Unsigned 32-bit subtraction: correct even when millis() wrapped between the
  // two readings (as long as the true gap is < 2^32 ms, i.e. < ~49.7 days).
  return nowMs - sinceMs;
}

uint32_t projectEpoch(uint32_t baseEpoch, uint32_t baseMs, uint32_t nowMs) {
  if (baseEpoch == 0) {
    return 0;  // no reference yet: never invent a time
  }
  return baseEpoch + elapsedMs(nowMs, baseMs) / 1000u;
}

FixFreshness classifyFix(uint32_t fixEpoch, uint32_t nowEpoch,
                         const Cadence& cadence) {
  if (fixEpoch == 0) {
    return FixFreshness::NoFixTime;
  }
  if (nowEpoch == 0) {
    return FixFreshness::NoReference;
  }
  if (fixEpoch > nowEpoch) {
    const uint32_t ahead = fixEpoch - nowEpoch;
    return (ahead > cadence.futureTolSec) ? FixFreshness::Future
                                          : FixFreshness::Fresh;
  }
  const uint32_t age = nowEpoch - fixEpoch;
  return (age > cadence.maxFixAgeSec) ? FixFreshness::Stale
                                      : FixFreshness::Fresh;
}

bool isFresh(FixFreshness f) { return f == FixFreshness::Fresh; }

bool sendAllowed(uint32_t nowMs, uint32_t lastSendMs, bool hasSent,
                 uint32_t sendIntervalSec) {
  if (!hasSent) {
    return true;
  }
  if (sendIntervalSec == 0) {
    return true;
  }
  const uint32_t intervalMs = sendIntervalSec * 1000u;
  return elapsedMs(nowMs, lastSendMs) >= intervalMs;
}

uint32_t timeUntilNextSendMs(uint32_t nowMs, uint32_t lastSendMs, bool hasSent,
                             uint32_t sendIntervalSec, uint32_t capMs) {
  if (!hasSent || sendIntervalSec == 0) {
    return 0;
  }
  const uint32_t intervalMs = sendIntervalSec * 1000u;
  const uint32_t elapsed = elapsedMs(nowMs, lastSendMs);
  if (elapsed >= intervalMs) {
    return 0;
  }
  return clipWait(intervalMs - elapsed, capMs);
}

uint32_t backoffMs(uint32_t baseMs, uint32_t capMs, uint8_t attempt) {
  if (baseMs == 0) {
    return 0;
  }
  uint32_t cap = capMs < baseMs ? baseMs : capMs;  // never below the base
  uint32_t result = baseMs;
  for (uint8_t i = 0; i < attempt; ++i) {
    if (result >= cap) {
      return cap;
    }
    // Double, but detect the overflow BEFORE it happens and clamp to the cap.
    if (result > cap / 2u) {
      return cap;
    }
    result *= 2u;
  }
  return result > cap ? cap : result;
}

uint32_t clipWait(uint32_t wantMs, uint32_t capMs) {
  return wantMs < capMs ? wantMs : capMs;
}

}  // namespace trackpolicy
