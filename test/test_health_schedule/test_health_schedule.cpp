// ---------------------------------------------------------------------------
// Hardware-free tests for the PURE health-report scheduling decision.
//
// Run with:  pio test -e native -f test_health_schedule
//
// Covered:
//   * first eligible send does not wait for the 5-min interval;
//   * 5-min normal cadence from the last SUCCESS;
//   * meaningful-change send at the earliest 60 s;
//   * UTC/TLS not ready -> WaitUtc/WaitTls, never Send;
//   * position priority with a 2-min maximum deferral;
//   * bounded backoff, no zero-wait loop, attempt != success;
//   * millis() wraparound.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cstdint>

#include "health_schedule.h"

namespace hs = healthschedule;

namespace {

hs::Input baseInput() {
  hs::Input in;
  in.utcReady = true;
  in.tlsReady = true;
  return in;
}

void assertWait(const hs::Decision& d, hs::WaitReason reason) {
  TEST_ASSERT_TRUE(d.action == hs::Action::Wait);
  TEST_ASSERT_TRUE(d.reason == reason);
  TEST_ASSERT_TRUE(d.waitMs >= 1u);
  TEST_ASSERT_FALSE(d.positionOverride);
}

void test_first_eligible_sends_immediately() {
  hs::Input in = baseInput();
  in.nowMs = 1000;
  const hs::Decision d = hs::decide(in);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);
  TEST_ASSERT_TRUE(d.reason == hs::WaitReason::None);
  TEST_ASSERT_EQUAL_UINT32(0u, d.waitMs);
  TEST_ASSERT_EQUAL_UINT32(0u, d.nextDeferSinceMs);
  TEST_ASSERT_FALSE(d.positionOverride);
}

void test_readiness_blocks_without_send_decision() {
  hs::Input in = baseInput();
  in.nowMs = 1000;
  in.utcReady = false;
  hs::Decision d = hs::decide(in);
  assertWait(d, hs::WaitReason::WaitUtc);

  in.utcReady = true;
  in.tlsReady = false;
  d = hs::decide(in);
  assertWait(d, hs::WaitReason::WaitTls);
}

void test_normal_interval_is_five_minutes_from_success() {
  hs::Input in = baseInput();
  in.lastSuccessMs = 1000;
  in.lastAttemptMs = 1000;
  in.hasSuccess = true;
  in.hasAttempt = true;
  in.nowMs = 1000 + hs::kNormalIntervalMs - 1;
  hs::Decision d = hs::decide(in);
  assertWait(d, hs::WaitReason::NotDue);
  TEST_ASSERT_EQUAL_UINT32(1u, d.waitMs);

  in.nowMs = 1000 + hs::kNormalIntervalMs;
  d = hs::decide(in);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);
  TEST_ASSERT_EQUAL_UINT32(0u, d.waitMs);
}

void test_meaningful_change_earliest_sixty_seconds() {
  hs::Input in = baseInput();
  in.lastSuccessMs = 1000;
  in.lastAttemptMs = 1000;
  in.lastChangeMs = 2000;
  in.hasSuccess = true;
  in.hasAttempt = true;
  in.hasChange = true;
  in.nowMs = 2000 + hs::kChangeMinGapMs - 1;
  hs::Decision d = hs::decide(in);
  assertWait(d, hs::WaitReason::NotDue);
  TEST_ASSERT_EQUAL_UINT32(1u, d.waitMs);

  in.nowMs = 2000 + hs::kChangeMinGapMs;
  d = hs::decide(in);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);

  // A change OLDER than the last success was already reported; it does not
  // trigger an early send.
  in.lastSuccessMs = 5000;
  in.lastAttemptMs = 5000;
  in.lastChangeMs = 4000;
  in.nowMs = 5000 + hs::kNormalIntervalMs - 1000;
  d = hs::decide(in);
  assertWait(d, hs::WaitReason::NotDue);
}

void test_failure_backoff_is_bounded_and_nonzero() {
  hs::Input in = baseInput();
  in.lastSuccessMs = 1000;
  in.lastAttemptMs = 1000;
  in.hasSuccess = true;
  in.hasAttempt = true;
  in.nowMs = 1000;
  in.consecutiveFailures = 1;
  hs::Decision d = hs::decide(in);
  assertWait(d, hs::WaitReason::Backoff);
  TEST_ASSERT_EQUAL_UINT32(30000u, d.waitMs);

  in.consecutiveFailures = 2;
  d = hs::decide(in);
  TEST_ASSERT_EQUAL_UINT32(60000u, d.waitMs);

  in.consecutiveFailures = 10;
  d = hs::decide(in);
  TEST_ASSERT_EQUAL_UINT32(hs::kBackoffCapMs, d.waitMs);

  in.consecutiveFailures = 1;
  in.nowMs = 1000 + hs::kBackoffBaseMs - 1;
  d = hs::decide(in);
  assertWait(d, hs::WaitReason::Backoff);
  TEST_ASSERT_EQUAL_UINT32(1u, d.waitMs);

  in.nowMs = 1000 + hs::kBackoffBaseMs;
  d = hs::decide(in);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);

  // A failure AFTER a normal-due success still waits out its backoff.
  in = baseInput();
  in.lastSuccessMs = 1000;
  in.hasSuccess = true;
  in.nowMs = 1000 + hs::kNormalIntervalMs + 1000;
  in.lastAttemptMs = in.nowMs;
  in.hasAttempt = true;
  in.consecutiveFailures = 1;
  d = hs::decide(in);
  assertWait(d, hs::WaitReason::Backoff);
  TEST_ASSERT_EQUAL_UINT32(30000u, d.waitMs);
}

void test_attempt_and_success_are_separate() {
  hs::Input in = baseInput();
  in.lastSuccessMs = 1000;
  in.lastAttemptMs = 5000;  // a failed attempt AFTER the success
  in.hasSuccess = true;
  in.hasAttempt = true;
  in.nowMs = 6000;
  in.consecutiveFailures = 1;
  hs::Decision d = hs::decide(in);
  assertWait(d, hs::WaitReason::Backoff);
  TEST_ASSERT_EQUAL_UINT32(29000u, d.waitMs);

  in.nowMs = 5000 + hs::kBackoffBaseMs;
  d = hs::decide(in);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);  // retry, not the 5-min gate

  // A success AFTER an old attempt: the 5-min cadence is from the success.
  in.lastAttemptMs = 1000;
  in.lastSuccessMs = 5000;
  in.consecutiveFailures = 0;
  in.nowMs = 6000;
  d = hs::decide(in);
  assertWait(d, hs::WaitReason::NotDue);
  TEST_ASSERT_EQUAL_UINT32(hs::kNormalIntervalMs - 1000u, d.waitMs);
}

void test_position_priority_and_max_deferral() {
  hs::Input in = baseInput();
  in.nowMs = 1000;
  in.positionBusy = true;
  hs::Decision d = hs::decide(in);
  assertWait(d, hs::WaitReason::PositionPriority);
  TEST_ASSERT_EQUAL_UINT32(hs::kMaxPositionDeferralMs, d.waitMs);
  TEST_ASSERT_EQUAL_UINT32(1000u, d.nextDeferSinceMs);

  in.deferSinceMs = 1000;
  in.hasDefer = true;
  in.nowMs = 1000 + hs::kMaxPositionDeferralMs - 1;
  d = hs::decide(in);
  assertWait(d, hs::WaitReason::PositionPriority);
  TEST_ASSERT_EQUAL_UINT32(1u, d.waitMs);

  in.nowMs = 1000 + hs::kMaxPositionDeferralMs;
  d = hs::decide(in);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);
  TEST_ASSERT_TRUE(d.positionOverride);
  TEST_ASSERT_EQUAL_UINT32(0u, d.nextDeferSinceMs);

  // Once position traffic is gone, a due health send is not deferred.
  in.deferSinceMs = 5000;
  in.hasDefer = true;
  in.positionBusy = false;
  in.nowMs = 6000;
  d = hs::decide(in);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);
  TEST_ASSERT_FALSE(d.positionOverride);
  TEST_ASSERT_EQUAL_UINT32(0u, d.nextDeferSinceMs);
}

void test_millis_wrap() {
  // Normal cadence across the wrap: 0x70000 = 458752 ms > 5 min.
  hs::Input in = baseInput();
  in.lastSuccessMs = 0xFFFF0000u;
  in.lastAttemptMs = 0xFFFF0000u;
  in.hasSuccess = true;
  in.hasAttempt = true;
  in.nowMs = 0x00060000u;
  hs::Decision d = hs::decide(in);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);

  // Backoff across the wrap: 0x3000 = 12288 ms since the attempt.
  in = baseInput();
  in.lastSuccessMs = 0xFFFF0000u;
  in.lastAttemptMs = 0xFFFFF000u;
  in.hasSuccess = true;
  in.hasAttempt = true;
  in.nowMs = 0x00002000u;
  in.consecutiveFailures = 1;
  d = hs::decide(in);
  assertWait(d, hs::WaitReason::Backoff);
  TEST_ASSERT_EQUAL_UINT32(30000u - 12288u, d.waitMs);

  // Position deferral across the wrap: 0x11000 = 69632 ms.
  in = baseInput();
  in.nowMs = 0x00010000u;
  in.positionBusy = true;
  in.deferSinceMs = 0xFFFFF000u;
  in.hasDefer = true;
  d = hs::decide(in);
  assertWait(d, hs::WaitReason::PositionPriority);
  TEST_ASSERT_EQUAL_UINT32(hs::kMaxPositionDeferralMs - 69632u, d.waitMs);
}

void test_wait_reasons_and_backoff_values() {
  TEST_ASSERT_EQUAL_STRING("none", hs::reasonText(hs::WaitReason::None));
  TEST_ASSERT_EQUAL_STRING("not_due",
                           hs::reasonText(hs::WaitReason::NotDue));
  TEST_ASSERT_EQUAL_STRING("position_priority",
                           hs::reasonText(hs::WaitReason::PositionPriority));
  TEST_ASSERT_EQUAL_STRING("backoff",
                           hs::reasonText(hs::WaitReason::Backoff));
  TEST_ASSERT_EQUAL_STRING("wait_utc",
                           hs::reasonText(hs::WaitReason::WaitUtc));
  TEST_ASSERT_EQUAL_STRING("wait_tls",
                           hs::reasonText(hs::WaitReason::WaitTls));

  const hs::Config cfg;
  TEST_ASSERT_EQUAL_UINT32(30000u, hs::backoffMs(cfg, 0));
  TEST_ASSERT_EQUAL_UINT32(30000u, hs::backoffMs(cfg, 1));
  TEST_ASSERT_EQUAL_UINT32(60000u, hs::backoffMs(cfg, 2));
  TEST_ASSERT_EQUAL_UINT32(120000u, hs::backoffMs(cfg, 3));
  TEST_ASSERT_EQUAL_UINT32(hs::kBackoffCapMs, hs::backoffMs(cfg, 200));

  hs::Config zero;
  zero.backoffBaseMs = 0;
  TEST_ASSERT_EQUAL_UINT32(1u, hs::backoffMs(zero, 1));
}

// millis()==0 is a VALID event time: validity flags, not the value, decide.
void test_zero_timestamp_is_a_real_event() {
  hs::Input in = baseInput();
  in.nowMs = hs::kNormalIntervalMs - 1;
  in.lastSuccessMs = 0;
  in.lastAttemptMs = 0;
  in.hasSuccess = true;
  in.hasAttempt = true;
  hs::Decision d = hs::decide(in);
  assertWait(d, hs::WaitReason::NotDue);
  TEST_ASSERT_EQUAL_UINT32(1u, d.waitMs);

  in.nowMs = hs::kNormalIntervalMs;
  d = hs::decide(in);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);

  // The SAME 0 timestamps without the flags mean "never": first eligible.
  hs::Input none = baseInput();
  none.nowMs = 1000;
  none.lastSuccessMs = 0;
  none.lastAttemptMs = 0;
  none.hasSuccess = false;
  none.hasAttempt = false;
  d = hs::decide(none);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);
  TEST_ASSERT_FALSE(d.nextDeferValid);
}

void test_zero_attempt_and_change_timestamps_are_valid() {
  // An attempt at 0 with one failure: backoff is measured from 0.
  hs::Input in = baseInput();
  in.nowMs = 10000;
  in.lastAttemptMs = 0;
  in.hasAttempt = true;
  in.consecutiveFailures = 1;
  hs::Decision d = hs::decide(in);
  assertWait(d, hs::WaitReason::Backoff);
  TEST_ASSERT_EQUAL_UINT32(hs::kBackoffBaseMs - 10000u, d.waitMs);

  // A change at millis()==0 is a REAL event (hasChange), and it must not break
  // the orphan-attempt backoff or produce a zero-wait loop.
  hs::Input c = baseInput();
  c.nowMs = 1000;
  c.lastAttemptMs = 0;
  c.lastChangeMs = 0;
  c.hasAttempt = true;
  c.hasChange = true;
  d = hs::decide(c);
  assertWait(d, hs::WaitReason::Backoff);  // 1000 < base backoff
  TEST_ASSERT_EQUAL_UINT32(hs::kBackoffBaseMs - 1000u, d.waitMs);
  TEST_ASSERT_FALSE(d.nextDeferValid);

  c.nowMs = hs::kBackoffBaseMs;
  d = hs::decide(c);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);
}

void test_deferral_at_zero_is_valid_and_validity_is_reported() {
  hs::Input in = baseInput();
  in.nowMs = 1000;
  in.positionBusy = true;
  hs::Decision d = hs::decide(in);
  TEST_ASSERT_TRUE(d.nextDeferValid);
  TEST_ASSERT_EQUAL_UINT32(1000u, d.nextDeferSinceMs);

  // A deferral that STARTED at millis()==0 is still a real deferral.
  hs::Input z = baseInput();
  z.nowMs = hs::kMaxPositionDeferralMs - 1;
  z.positionBusy = true;
  z.deferSinceMs = 0;
  z.hasDefer = true;
  d = hs::decide(z);
  assertWait(d, hs::WaitReason::PositionPriority);
  TEST_ASSERT_TRUE(d.nextDeferValid);
  TEST_ASSERT_EQUAL_UINT32(1u, d.waitMs);

  z.nowMs = hs::kMaxPositionDeferralMs;
  d = hs::decide(z);
  TEST_ASSERT_TRUE(d.action == hs::Action::Send);
  TEST_ASSERT_TRUE(d.positionOverride);
  TEST_ASSERT_FALSE(d.nextDeferValid);
}

}  // namespace

void setUp(void) {}
void tearDown(void) {}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_first_eligible_sends_immediately);
  RUN_TEST(test_readiness_blocks_without_send_decision);
  RUN_TEST(test_normal_interval_is_five_minutes_from_success);
  RUN_TEST(test_meaningful_change_earliest_sixty_seconds);
  RUN_TEST(test_failure_backoff_is_bounded_and_nonzero);
  RUN_TEST(test_attempt_and_success_are_separate);
  RUN_TEST(test_position_priority_and_max_deferral);
  RUN_TEST(test_millis_wrap);
  RUN_TEST(test_wait_reasons_and_backoff_values);
  RUN_TEST(test_zero_timestamp_is_a_real_event);
  RUN_TEST(test_zero_attempt_and_change_timestamps_are_valid);
  RUN_TEST(test_deferral_at_zero_is_valid_and_validity_is_reported);

  return UNITY_END();
}
