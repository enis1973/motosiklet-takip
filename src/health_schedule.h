#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// PURE health-report scheduling decision (Arduino-free).
//
// This module decides ONLY "send now / wait, and why". It performs no I/O and
// is NOT wired into tracker::run/step, HTTP or the server.
//
// Rules encoded here:
//   * normal cadence: 5 min from the last SUCCESSFUL health send;
//   * a MEANINGFUL state change may send earlier, but not before 60 s after the
//     change and not before 60 s after the last attempt (anti-flood);
//   * the FIRST eligible send never waits for the 5-min interval;
//   * if UTC or TLS is not ready, NO send decision is made: the reason is
//     WaitUtc / WaitTls (the caller keeps its own readiness checks);
//   * position traffic has priority, but a continuous backlog may defer health
//     for at most `maxPositionDeferralMs` (default 2 min). After that the
//     decision is Send with `positionOverride=true`;
//   * failures use a bounded exponential backoff; every Wait decision carries a
//     waitMs >= 1 so a caller cannot spin in a zero-wait loop;
//   * `lastAttemptMs` (attempt) and `lastSuccessMs` (success) are separate:
//     normal cadence uses success, backoff uses attempt;
//   * every elapsed calculation uses unsigned 32-bit subtraction, so millis()
//     wrap is handled.
// ---------------------------------------------------------------------------

namespace healthschedule {

constexpr uint32_t kNormalIntervalMs      = 300000;  // 5 min after success
constexpr uint32_t kChangeMinGapMs        = 60000;   // earliest after a change
constexpr uint32_t kMaxPositionDeferralMs = 120000;  // max 2 min behind position
constexpr uint32_t kBackoffBaseMs         = 30000;   // first failed retry
constexpr uint32_t kBackoffCapMs          = 300000;  // bounded ceiling
constexpr uint32_t kBlockedWaitMs         = 1000;    // non-zero blocker wait

enum class Action : uint8_t { Send, Wait };

enum class WaitReason : uint8_t {
  None = 0,
  NotDue,
  PositionPriority,
  Backoff,
  WaitUtc,
  WaitTls,
};

struct Config {
  uint32_t normalIntervalMs = kNormalIntervalMs;
  uint32_t changeMinGapMs = kChangeMinGapMs;
  uint32_t maxPositionDeferralMs = kMaxPositionDeferralMs;
  uint32_t backoffBaseMs = kBackoffBaseMs;
  uint32_t backoffCapMs = kBackoffCapMs;
};

struct Input {
  uint32_t nowMs = 0;
  // Timestamp AND validity are separate: a real event may legitimately happen at
  // millis() == 0, so `...Ms == 0` is NEVER used as "never happened".
  uint32_t lastAttemptMs = 0;   // meaningful only when hasAttempt
  uint32_t lastSuccessMs = 0;   // meaningful only when hasSuccess
  uint32_t lastChangeMs = 0;    // meaningful only when hasChange
  uint32_t deferSinceMs = 0;    // meaningful only when hasDefer
  bool hasAttempt = false;      // a real health attempt happened
  bool hasSuccess = false;      // a real accepted health send happened
  bool hasChange = false;       // a real meaningful change happened
  bool hasDefer = false;        // a position-priority deferral was started
  bool utcReady = false;
  bool tlsReady = false;
  bool positionBusy = false;
  uint8_t consecutiveFailures = 0;
};

struct Decision {
  Action action = Action::Wait;
  WaitReason reason = WaitReason::NotDue;
  uint32_t waitMs = kBlockedWaitMs;  // always >= 1 for Wait
  uint32_t nextDeferSinceMs = 0;     // caller persists this
  bool nextDeferValid = false;       // ...and only when this is true
  bool positionOverride = false;     // Send despite positionBusy (max deferral)
};

// Unsigned, wraparound-safe elapsed time.
uint32_t elapsedMs(uint32_t nowMs, uint32_t sinceMs);

// Bounded exponential backoff: first failure -> base, then doubling, capped.
uint32_t backoffMs(const Config& cfg, uint8_t failures);

const char* reasonText(WaitReason r);

// The ONE pure scheduling decision. The caller supplies the observation times;
// this function never reads a clock and never fabricates a time.
Decision decide(const Input& in, const Config& cfg = Config{});

}  // namespace healthschedule
