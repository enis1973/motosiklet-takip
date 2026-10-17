#include "health_schedule.h"

// ---------------------------------------------------------------------------
// Pure scheduling implementation. No clock read, no I/O, no tracker/HTTP link.
// ---------------------------------------------------------------------------

namespace healthschedule {

namespace {

uint32_t atLeastOne(uint32_t ms) { return ms == 0 ? 1u : ms; }

}  // namespace

uint32_t elapsedMs(uint32_t nowMs, uint32_t sinceMs) { return nowMs - sinceMs; }

uint32_t backoffMs(const Config& cfg, uint8_t failures) {
  if (cfg.backoffBaseMs == 0) {
    return 1;  // never a zero-wait retry
  }
  const uint32_t cap =
      cfg.backoffCapMs < cfg.backoffBaseMs ? cfg.backoffBaseMs
                                           : cfg.backoffCapMs;
  uint32_t result = cfg.backoffBaseMs;
  const uint8_t shifts = failures > 0 ? static_cast<uint8_t>(failures - 1) : 0;
  for (uint8_t i = 0; i < shifts; ++i) {
    if (result >= cap) {
      return cap;
    }
    if (result > cap / 2u) {
      return cap;
    }
    result *= 2u;
  }
  return result > cap ? cap : result;
}

const char* reasonText(WaitReason r) {
  switch (r) {
    case WaitReason::None:             return "none";
    case WaitReason::NotDue:           return "not_due";
    case WaitReason::PositionPriority: return "position_priority";
    case WaitReason::Backoff:          return "backoff";
    case WaitReason::WaitUtc:          return "wait_utc";
    case WaitReason::WaitTls:          return "wait_tls";
  }
  return "unknown";
}

Decision decide(const Input& in, const Config& cfg) {
  Decision d;
  d.nextDeferSinceMs = in.hasDefer ? in.deferSinceMs : 0;
  d.nextDeferValid = in.hasDefer;

  // Readiness gates: do NOT make a send decision when UTC/TLS is not ready.
  if (!in.utcReady) {
    d.action = Action::Wait;
    d.reason = WaitReason::WaitUtc;
    d.waitMs = kBlockedWaitMs;
    return d;
  }
  if (!in.tlsReady) {
    d.action = Action::Wait;
    d.reason = WaitReason::WaitTls;
    d.waitMs = kBlockedWaitMs;
    return d;
  }

  const uint32_t now = in.nowMs;
  // EXPLICIT validity: timestamp 0 is a valid event time.
  const bool hasSuccess = in.hasSuccess;
  const bool hasAttempt = in.hasAttempt;
  const bool firstEligible = !hasSuccess && !hasAttempt;

  const uint32_t sinceSuccess =
      hasSuccess ? elapsedMs(now, in.lastSuccessMs) : 0;
  const bool normalDue = hasSuccess && sinceSuccess >= cfg.normalIntervalMs;

  const bool changeNewer =
      in.hasChange &&
      (!hasSuccess || elapsedMs(now, in.lastChangeMs) < sinceSuccess);
  const uint32_t sinceChange =
      in.hasChange ? elapsedMs(now, in.lastChangeMs) : 0;
  const uint32_t sinceAttempt =
      hasAttempt ? elapsedMs(now, in.lastAttemptMs) : 0;
  const bool changeDue =
      changeNewer && sinceChange >= cfg.changeMinGapMs &&
      (!hasAttempt || sinceAttempt >= cfg.changeMinGapMs);

  const uint32_t backoff = backoffMs(cfg, in.consecutiveFailures);
  const bool failurePending =
      in.consecutiveFailures > 0 &&
      (!hasAttempt || sinceAttempt < backoff);
  const bool retryDue =
      in.consecutiveFailures > 0 && hasAttempt && sinceAttempt >= backoff;

  // An attempt without a recorded failure (inconsistent caller state) is still
  // retried after the base backoff, never in a zero-wait loop.
  const bool orphanAttempt =
      !hasSuccess && hasAttempt && in.consecutiveFailures == 0;
  const bool orphanPending = orphanAttempt && sinceAttempt < cfg.backoffBaseMs;
  const bool orphanDue = orphanAttempt && sinceAttempt >= cfg.backoffBaseMs;

  // A pending failure blocks every other due reason first.
  if (failurePending) {
    d.action = Action::Wait;
    d.reason = WaitReason::Backoff;
    d.waitMs = atLeastOne(hasAttempt ? (backoff - sinceAttempt) : backoff);
    d.nextDeferSinceMs = 0;
    d.nextDeferValid = false;
    return d;
  }
  if (orphanPending) {
    d.action = Action::Wait;
    d.reason = WaitReason::Backoff;
    d.waitMs = atLeastOne(cfg.backoffBaseMs - sinceAttempt);
    d.nextDeferSinceMs = 0;
    d.nextDeferValid = false;
    return d;
  }

  const bool due = firstEligible || normalDue || changeDue || retryDue ||
                   orphanDue;

  if (!due) {
    uint32_t wait = 0xFFFFFFFFu;
    if (hasSuccess && sinceSuccess < cfg.normalIntervalMs) {
      wait = cfg.normalIntervalMs - sinceSuccess;
    }
    if (changeNewer && sinceChange < cfg.changeMinGapMs) {
      const uint32_t rem = cfg.changeMinGapMs - sinceChange;
      if (rem < wait) {
        wait = rem;
      }
    }
    if (changeNewer && hasAttempt && sinceAttempt < cfg.changeMinGapMs) {
      const uint32_t rem = cfg.changeMinGapMs - sinceAttempt;
      if (rem < wait) {
        wait = rem;
      }
    }
    d.action = Action::Wait;
    d.reason = WaitReason::NotDue;
    d.waitMs = atLeastOne(wait == 0xFFFFFFFFu ? 1u : wait);
    d.nextDeferSinceMs = 0;
    d.nextDeferValid = false;
    return d;
  }

  // Position traffic has priority, but only up to a bounded deferral. After
  // that the caller may send health even while a position is due (it still
  // serialises the actual UART exchange).
  if (in.positionBusy) {
    if (!in.hasDefer) {
      d.action = Action::Wait;
      d.reason = WaitReason::PositionPriority;
      d.waitMs = atLeastOne(cfg.maxPositionDeferralMs);
      d.nextDeferSinceMs = now;
      d.nextDeferValid = true;
      return d;
    }
    const uint32_t deferred = elapsedMs(now, in.deferSinceMs);
    if (deferred < cfg.maxPositionDeferralMs) {
      d.action = Action::Wait;
      d.reason = WaitReason::PositionPriority;
      d.waitMs = atLeastOne(cfg.maxPositionDeferralMs - deferred);
      d.nextDeferSinceMs = in.deferSinceMs;
      d.nextDeferValid = true;
      return d;
    }
    // Max deferral reached: health gets its turn despite the backlog.
    d.action = Action::Send;
    d.reason = WaitReason::None;
    d.waitMs = 0;
    d.nextDeferSinceMs = 0;
    d.nextDeferValid = false;
    d.positionOverride = true;
    return d;
  }

  d.action = Action::Send;
  d.reason = WaitReason::None;
  d.waitMs = 0;
  d.nextDeferSinceMs = 0;
  d.nextDeferValid = false;
  return d;
}

}  // namespace healthschedule
