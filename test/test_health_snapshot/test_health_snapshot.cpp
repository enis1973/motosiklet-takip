// ---------------------------------------------------------------------------
// Hardware-free tests for the tracker::Status -> health_report::Snapshot
// mapping.
//
// Run with:  pio test -e native -f test_health_snapshot
//
// Covered:
//   * position counters and health-report counters stay separate;
//   * the last parsed measurement's field validity + quality label survive;
//   * accepted-fix age vs last-send age keep never/unknown/valid;
//   * cached netReady/TLS flags are NOT connectivity evidence: only a completed
//     observation becomes Yes/No, an inconclusive one stays Unknown;
//   * observation ages are wrap-safe and 0 is a valid age (never fabricated);
//   * health counters come only from the health fields (0/false until a real
//     health request exists);
//   * an HTTP status is unknown until an attempt actually happened;
//   * boot identity validity is preserved.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <string>

#include "health_snapshot.h"
#include "health_report.h"
#include "tracker.h"

namespace hr = healthreport;
using hr::AgeState;
using hr::BatterySource;
using hr::ErrorClass;
using hr::HealthClass;
using hr::QualityClass;
using hr::ReportState;
using hr::TriState;

namespace {

constexpr uint32_t kRefEpoch = 1792227405u;
constexpr uint32_t kNowMs = 13000u;       // projected now = kRefEpoch + 12
constexpr uint32_t kProjectedNow = kRefEpoch + 12u;

tracker::Status baseStatus() {
  tracker::Status st;
  st.haveReference = true;
  st.refEpoch = kRefEpoch;
  st.refMs = 1000;
  st.lastFixEpoch = kRefEpoch;            // 12 s old at kNowMs
  st.lastFixModeValid = true;
  st.lastFixMode = 3;
  st.lastSatsValid = true;
  st.lastSats = 36;
  st.lastHdopValid = true;
  st.lastHdop = 1.3;
  st.lastPdopValid = true;
  st.lastPdop = 1.7;
  st.lastQualityValid = true;
  st.lastQualityClass = 0;                // GOOD
  st.healthClass = "GNSS_NO_FIX";
  st.healthReason = "no valid GNSS fix/UTC yet";
  st.lastErrorClass = "GNSS";

  st.hasAcceptedSend = true;
  st.lastHttpEpoch = kRefEpoch - 28u;     // 40 s old at kNowMs
  st.attemptCount = 5;
  st.successCount = 5;
  st.httpFailures = 0;
  st.lastHttpStatus = 200;

  st.queue.count = 0;
  st.queue.pushed = 7;
  st.queue.popped = 5;
  st.queue.dropped = 0;
  st.queueSent = 5;

  // Cached evidence WITH NO observation time: must not become Yes/No.
  st.netReady = true;
  st.contextVerified = true;
  st.clockReady = true;
  st.lastNetOutcome = "READY";
  return st;
}

hr::SourceIdentity identity() {
  hr::SourceIdentity src;
  src.id = "tuareg660-01";
  src.firmware = "Oct 16 2026 19:39:16";
  src.bootValid = true;
  src.bootCount = 28;
  return src;
}

bool has(const std::string& q, const char* token) {
  return q.find(token) != std::string::npos;
}

std::string queryOf(const tracker::Status& st, const hr::SourceIdentity& src,
                    uint32_t nowMs) {
  const hr::Snapshot s = hr::snapshotFromTracker(st, src, nowMs);
  std::string q;
  std::string reason;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  return q;
}

void test_maps_position_and_measurement_quality() {
  const tracker::Status st = baseStatus();
  const hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);

  TEST_ASSERT_EQUAL_STRING("tuareg660-01", s.id.c_str());
  TEST_ASSERT_EQUAL_STRING("Oct 16 2026 19:39:16", s.firmware.c_str());
  TEST_ASSERT_TRUE(s.bootValid);
  TEST_ASSERT_EQUAL_UINT32(28u, s.bootCount);
  TEST_ASSERT_TRUE(s.uptimeValid);
  TEST_ASSERT_EQUAL_UINT32(kNowMs, s.uptimeMs);
  TEST_ASSERT_TRUE(s.utcValid);
  TEST_ASSERT_EQUAL_UINT32(kProjectedNow, s.utcEpoch);
  TEST_ASSERT_TRUE(s.utcProjected);

  TEST_ASSERT_TRUE(s.health == HealthClass::GnssNoFix);
  TEST_ASSERT_TRUE(s.error == ErrorClass::Gnss);

  TEST_ASSERT_TRUE(s.fixModeValid);
  TEST_ASSERT_EQUAL_INT(3, s.fixMode);
  TEST_ASSERT_TRUE(s.satsValid);
  TEST_ASSERT_EQUAL_INT(36, s.sats);
  TEST_ASSERT_TRUE(s.hdopValid);
  TEST_ASSERT_TRUE(s.pdopValid);
  TEST_ASSERT_TRUE(s.qualityValid);
  TEST_ASSERT_TRUE(s.quality == QualityClass::Good);

  TEST_ASSERT_TRUE(s.fixAge == AgeState::Valid);
  TEST_ASSERT_EQUAL_UINT32(12u, s.fixAgeSec);
  TEST_ASSERT_TRUE(s.sendAge == AgeState::Valid);
  TEST_ASSERT_EQUAL_UINT32(40u, s.sendAgeSec);

  TEST_ASSERT_EQUAL_UINT32(0u, s.queueDepth);
  TEST_ASSERT_EQUAL_UINT32(7u, s.queuePushed);
  TEST_ASSERT_EQUAL_UINT32(5u, s.queueSent);
  TEST_ASSERT_EQUAL_UINT32(0u, s.queueDropped);
  TEST_ASSERT_EQUAL_UINT32(5u, s.attempts);
  TEST_ASSERT_EQUAL_UINT32(5u, s.successes);
  TEST_ASSERT_EQUAL_UINT32(0u, s.failures);
  TEST_ASSERT_TRUE(s.httpValid);
  TEST_ASSERT_EQUAL_INT(200, s.lastHttpStatus);

  const std::string q = queryOf(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(has(q, "qc=good"));
  TEST_ASSERT_TRUE(has(q, "fix_age_s=12"));
  TEST_ASSERT_TRUE(has(q, "send_age_s=40"));
  TEST_ASSERT_TRUE(has(q, "q=0"));
  TEST_ASSERT_TRUE(has(q, "qp=7"));
  TEST_ASSERT_TRUE(has(q, "qs=5"));
  TEST_ASSERT_TRUE(has(q, "qd=0"));
  TEST_ASSERT_TRUE(has(q, "att=5"));
  TEST_ASSERT_TRUE(has(q, "sent=5"));
  TEST_ASSERT_TRUE(has(q, "fail=0"));
  TEST_ASSERT_TRUE(has(q, "http=200"));
}

void test_cached_net_tls_is_unknown() {
  tracker::Status st = baseStatus();
  st.netReady = true;
  st.contextVerified = true;
  st.lastNetOutcome = "READY";
  hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.netReady == TriState::Unknown);
  TEST_ASSERT_TRUE(s.tlsVerified == TriState::Unknown);
  TEST_ASSERT_TRUE(s.netOutcome.empty());

  st.netReady = false;
  st.contextVerified = false;
  st.lastNetOutcome = "NO_PDP_DEFINED";
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.netReady == TriState::Unknown);
  TEST_ASSERT_TRUE(s.tlsVerified == TriState::Unknown);
  TEST_ASSERT_TRUE(s.netOutcome.empty());

  const std::string q = queryOf(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(has(q, "net=unknown"));
  TEST_ASSERT_TRUE(has(q, "tls=unknown"));
  TEST_ASSERT_TRUE(has(q, "nm=unknown"));
}

void test_age_states_and_future_timestamp() {
  tracker::Status st;
  st.lastFixEpoch = 0;
  st.hasAcceptedSend = false;
  st.successCount = 0;
  st.lastHttpEpoch = 0;
  hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.fixAge == AgeState::Never);
  TEST_ASSERT_TRUE(s.sendAge == AgeState::Never);

  st.haveReference = false;
  st.lastFixEpoch = kRefEpoch;
  st.hasAcceptedSend = true;
  st.successCount = 1;
  st.lastHttpEpoch = kRefEpoch - 10u;
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.fixAge == AgeState::Unknown);
  TEST_ASSERT_TRUE(s.sendAge == AgeState::Unknown);

  // A future timestamp is not a 0-second age; it is unknown.
  st.haveReference = true;
  st.refEpoch = kRefEpoch;
  st.refMs = 1000;
  st.lastFixEpoch = kProjectedNow + 5u;
  st.lastHttpEpoch = kProjectedNow + 5u;
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.fixAge == AgeState::Unknown);
  TEST_ASSERT_TRUE(s.sendAge == AgeState::Unknown);

  // A real age of ZERO is Valid (not Never/Unknown).
  st.lastFixEpoch = kProjectedNow;
  st.lastHttpEpoch = kProjectedNow;
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.fixAge == AgeState::Valid);
  TEST_ASSERT_EQUAL_UINT32(0u, s.fixAgeSec);
  TEST_ASSERT_TRUE(s.sendAge == AgeState::Valid);
  TEST_ASSERT_EQUAL_UINT32(0u, s.sendAgeSec);
}

void test_quality_and_field_validity_are_separate() {
  tracker::Status st = baseStatus();
  st.lastFixModeValid = false;
  st.lastFixMode = 3;
  st.lastSatsValid = false;
  st.lastSats = 36;
  st.lastHdopValid = false;
  st.lastHdop = 1.3;
  st.lastPdopValid = false;
  st.lastPdop = 1.7;
  st.lastQualityValid = false;
  st.lastQualityClass = 2;

  hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_FALSE(s.fixModeValid);
  TEST_ASSERT_FALSE(s.satsValid);
  TEST_ASSERT_FALSE(s.hdopValid);
  TEST_ASSERT_FALSE(s.pdopValid);
  TEST_ASSERT_FALSE(s.qualityValid);
  TEST_ASSERT_TRUE(s.quality == QualityClass::Unknown);

  std::string q = queryOf(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(has(q, "fix=unknown"));
  TEST_ASSERT_TRUE(has(q, "sats=unknown"));
  TEST_ASSERT_TRUE(has(q, "hdop=unknown"));
  TEST_ASSERT_TRUE(has(q, "pdop=unknown"));
  TEST_ASSERT_TRUE(has(q, "qc=unknown"));

  st.lastQualityValid = true;
  st.lastQualityClass = 1;               // FAIR
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.qualityValid);
  TEST_ASSERT_TRUE(s.quality == QualityClass::Fair);
  q = queryOf(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(has(q, "qc=fair"));

  st.lastQualityClass = 2;               // REJECTED
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.quality == QualityClass::Rejected);
  TEST_ASSERT_TRUE(has(queryOf(st, identity(), kNowMs), "qc=rejected"));
}

void test_position_and_health_counters_are_separate() {
  tracker::Status st = baseStatus();
  st.attemptCount = 5;
  st.successCount = 3;
  st.httpFailures = 2;
  st.lastHttpStatus = 500;
  st.queue.count = 3;
  st.queue.pushed = 9;
  st.queueSent = 3;
  st.queue.dropped = 1;

  const hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_EQUAL_UINT32(3u, s.queueDepth);
  TEST_ASSERT_EQUAL_UINT32(9u, s.queuePushed);
  TEST_ASSERT_EQUAL_UINT32(3u, s.queueSent);
  TEST_ASSERT_EQUAL_UINT32(1u, s.queueDropped);
  TEST_ASSERT_EQUAL_UINT32(5u, s.attempts);
  TEST_ASSERT_EQUAL_UINT32(3u, s.successes);
  TEST_ASSERT_EQUAL_UINT32(2u, s.failures);
  TEST_ASSERT_TRUE(s.httpValid);
  TEST_ASSERT_EQUAL_INT(500, s.lastHttpStatus);

  // Health-report counters are NOT the position counters.
  TEST_ASSERT_TRUE(s.reportState == ReportState::Unknown);
  TEST_ASSERT_EQUAL_UINT32(0u, s.reportFailures);
  TEST_ASSERT_FALSE(s.reportHttpValid);
  TEST_ASSERT_EQUAL_INT(-1, s.lastReportHttpStatus);

  const std::string q = queryOf(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(has(q, "fail=2"));
  TEST_ASSERT_TRUE(has(q, "http=500"));
  TEST_ASSERT_TRUE(has(q, "hr_fail=0"));
  TEST_ASSERT_TRUE(has(q, "hr_last=unknown"));
  TEST_ASSERT_TRUE(has(q, "hr=unknown"));
}

void test_http_unknown_before_attempt() {
  tracker::Status st = baseStatus();
  st.attemptCount = 0;
  st.lastHttpStatus = 200;               // must be ignored: no attempt
  hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_FALSE(s.httpValid);
  TEST_ASSERT_TRUE(has(queryOf(st, identity(), kNowMs), "http=unknown"));

  st.attemptCount = 1;
  st.lastHttpStatus = -1;                // attempt, but no parsed status
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_FALSE(s.httpValid);
  TEST_ASSERT_TRUE(has(queryOf(st, identity(), kNowMs), "http=unknown"));

  st.lastHttpStatus = 0;                 // a REAL transport-failure status
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.httpValid);
  TEST_ASSERT_TRUE(has(queryOf(st, identity(), kNowMs), "http=0"));
}

void test_error_and_health_class_mapping() {
  const struct {
    const char* text;
    ErrorClass expected;
  } errors[] = {
      {"", ErrorClass::Unknown},       {"NONE", ErrorClass::None},
      {"GNSS", ErrorClass::Gnss},      {"NETWORK", ErrorClass::Network},
      {"HTTP", ErrorClass::Http},      {"AT_DESYNC", ErrorClass::AtDesync},
      {"STORAGE", ErrorClass::Storage}, {"weird", ErrorClass::Unknown},
  };
  for (const auto& e : errors) {
    tracker::Status st = baseStatus();
    st.lastErrorClass = e.text;
    st.successCount = (e.text[0] == '\0') ? 0u : 1u;
    const hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
    TEST_ASSERT_TRUE(s.error == e.expected);
  }

  // An empty class after a success is NONE, not UNKNOWN.
  tracker::Status st = baseStatus();
  st.lastErrorClass.clear();
  st.successCount = 1;
  hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.error == ErrorClass::None);
  TEST_ASSERT_TRUE(has(queryOf(st, identity(), kNowMs), "err=none"));

  const struct {
    const char* text;
    HealthClass expected;
  } health[] = {
      {"", HealthClass::Unknown},
      {"IDLE", HealthClass::Idle},
      {"GNSS_NO_FIX", HealthClass::GnssNoFix},
      {"QUALITY_REJECTED", HealthClass::QualityRejected},
      {"ANCHOR_PENDING", HealthClass::AnchorPending},
      {"NETWORK", HealthClass::Network},
      {"TLS", HealthClass::Tls},
      {"HTTP", HealthClass::Http},
      {"AT_DESYNC", HealthClass::AtDesync},
      {"RECOVERY", HealthClass::Recovery},
      {"OK", HealthClass::Ok},
      {"weird", HealthClass::Unknown},
  };
  for (const auto& h : health) {
    tracker::Status hs = baseStatus();
    hs.healthClass = h.text;
    const hr::Snapshot hsSnapshot =
        hr::snapshotFromTracker(hs, identity(), kNowMs);
    TEST_ASSERT_TRUE(hsSnapshot.health == h.expected);
  }
}

void test_net_observation_tristate_and_wrap_safe_age() {
  tracker::Status st = baseStatus();  // netReady=true, but NO observation yet
  hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.netReady == TriState::Unknown);
  TEST_ASSERT_TRUE(s.netAge == AgeState::Never);
  TEST_ASSERT_TRUE(has(queryOf(st, identity(), kNowMs), "net_age_s=never"));

  st.hasNetObservation = true;
  st.lastNetObservationKnown = false;   // inconclusive -> NOT "no network"
  st.lastNetObservedReady = false;
  st.lastNetOutcome = "BOUNDED_ROUND";
  st.lastNetObservationMs = kNowMs;
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.netReady == TriState::Unknown);
  TEST_ASSERT_TRUE(s.netOutcome.empty());
  TEST_ASSERT_TRUE(s.netAge == AgeState::Valid);
  TEST_ASSERT_EQUAL_UINT32(0u, s.netAgeSec);  // 0 is a valid age
  TEST_ASSERT_TRUE(has(queryOf(st, identity(), kNowMs), "net_age_s=0"));

  st.lastNetObservationKnown = true;    // a MEASURED negative becomes No
  st.lastNetObservedReady = false;
  st.lastNetOutcome = "NOT_REGISTERED";
  st.lastNetObservationMs = kNowMs - 7000u;
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.netReady == TriState::No);
  TEST_ASSERT_TRUE(s.netOutcome == "NOT_REGISTERED");
  TEST_ASSERT_EQUAL_UINT32(7u, s.netAgeSec);

  // millis() wrap: observation "before" the wrap, now after it.
  tracker::Status wt = baseStatus();
  wt.hasNetObservation = true;
  wt.lastNetObservationKnown = true;
  wt.lastNetObservedReady = true;
  wt.lastNetObservationMs = 0xFFFFF000u;
  s = hr::snapshotFromTracker(wt, identity(), 1000u);
  TEST_ASSERT_TRUE(s.netReady == TriState::Yes);
  TEST_ASSERT_TRUE(s.netAge == AgeState::Valid);
  TEST_ASSERT_EQUAL_UINT32(5u, s.netAgeSec);  // 1000 - 0xFFFFF000 (wrap) = 5096 ms
}

void test_tls_observation_only_counts_a_completed_verification() {
  tracker::Status st = baseStatus();  // contextVerified=true cached only
  hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.tlsVerified == TriState::Unknown);
  TEST_ASSERT_TRUE(s.tlsAge == AgeState::Never);

  st.hasTlsObservation = true;
  st.lastTlsObservationMs = kNowMs - 9000u;
  st.lastTlsObservedVerified = false;
  st.lastTlsObservationKnown = false;  // failed/partial run stays Unknown
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.tlsVerified == TriState::Unknown);
  TEST_ASSERT_TRUE(s.tlsAge == AgeState::Valid);
  TEST_ASSERT_EQUAL_UINT32(9u, s.tlsAgeSec);
  TEST_ASSERT_TRUE(has(queryOf(st, identity(), kNowMs), "tls_age_s=9"));

  st.lastTlsObservedVerified = true;
  st.lastTlsObservationKnown = true;
  s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(s.tlsVerified == TriState::Yes);
  TEST_ASSERT_TRUE(has(queryOf(st, identity(), kNowMs), "tls=1"));
}

void test_health_counters_come_only_from_health_fields() {
  tracker::Status st = baseStatus();  // position counters are set
  st.healthReportAttempts = 2;
  st.healthReportSuccesses = 1;
  st.healthReportFailures = 1;
  st.healthReportConsecutiveFailures = 1;
  st.hasHealthReportAttempt = true;
  st.hasHealthReportSuccess = true;
  st.lastHealthReportAttemptMs = kNowMs - 5000u;
  st.lastHealthReportSuccessMs = kNowMs - 20000u;
  st.lastHealthReportHttpStatus = 503;
  st.healthReportState = "fail";

  const hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
  TEST_ASSERT_EQUAL_UINT32(2u, s.reportAttempts);
  TEST_ASSERT_EQUAL_UINT32(1u, s.reportSuccesses);
  TEST_ASSERT_EQUAL_UINT32(1u, s.reportFailures);
  TEST_ASSERT_TRUE(s.reportState == ReportState::Fail);
  TEST_ASSERT_TRUE(s.reportHttpValid);
  TEST_ASSERT_EQUAL_INT(503, s.lastReportHttpStatus);
  TEST_ASSERT_EQUAL_UINT32(5u, s.attempts);  // position counters untouched

  const std::string q = queryOf(st, identity(), kNowMs);
  TEST_ASSERT_TRUE(has(q, "hr=fail"));
  TEST_ASSERT_TRUE(has(q, "hr_att=2"));
  TEST_ASSERT_TRUE(has(q, "hr_sent=1"));
  TEST_ASSERT_TRUE(has(q, "hr_fail=1"));
  TEST_ASSERT_TRUE(has(q, "hr_last=503"));

  // A status code WITHOUT an attempt must not become a health result.
  tracker::Status noAttempt = baseStatus();
  noAttempt.lastHealthReportHttpStatus = 503;
  const hr::Snapshot s2 = hr::snapshotFromTracker(noAttempt, identity(), kNowMs);
  TEST_ASSERT_FALSE(s2.reportHttpValid);
  TEST_ASSERT_EQUAL_INT(-1, s2.lastReportHttpStatus);
  TEST_ASSERT_TRUE(s2.reportState == ReportState::Unknown);
}

// Tracker blocker tokens are preserved end-to-end (snapshot -> query).
void test_health_blocker_states_are_preserved_end_to_end() {
  const struct {
    const char* token;
    ReportState expected;
  } cases[] = {
      {"disabled", ReportState::Disabled},
      {"not_configured", ReportState::NotConfigured},
      {"invalid_target", ReportState::InvalidTarget},
      {"blocked", ReportState::Blocked},
      {"preparation_failed", ReportState::PreparationFailed},
  };
  for (const auto& c : cases) {
    tracker::Status st = baseStatus();
    st.healthReportState = c.token;
    const hr::Snapshot s = hr::snapshotFromTracker(st, identity(), kNowMs);
    TEST_ASSERT_TRUE(s.reportState == c.expected);
    const std::string q = queryOf(st, identity(), kNowMs);
    TEST_ASSERT_TRUE(has(q, (std::string("hr=") + c.token).c_str()));
  }
}

void test_identity_and_boot_validity() {
  tracker::Status st = baseStatus();
  hr::SourceIdentity src = identity();
  src.bootValid = false;
  src.bootCount = 99;                    // value must not become a real boot
  hr::Snapshot s = hr::snapshotFromTracker(st, src, kNowMs);
  TEST_ASSERT_FALSE(s.bootValid);
  TEST_ASSERT_EQUAL_UINT32(99u, s.bootCount);
  TEST_ASSERT_TRUE(has(queryOf(st, src, kNowMs), "boot=unknown"));

  src.bootValid = true;
  src.bootCount = 28;
  s = hr::snapshotFromTracker(st, src, kNowMs);
  TEST_ASSERT_TRUE(s.bootValid);
  TEST_ASSERT_TRUE(has(queryOf(st, src, kNowMs), "boot=28"));
}

}  // namespace

void setUp(void) {}
void tearDown(void) {}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_maps_position_and_measurement_quality);
  RUN_TEST(test_cached_net_tls_is_unknown);
  RUN_TEST(test_net_observation_tristate_and_wrap_safe_age);
  RUN_TEST(test_tls_observation_only_counts_a_completed_verification);
  RUN_TEST(test_age_states_and_future_timestamp);
  RUN_TEST(test_quality_and_field_validity_are_separate);
  RUN_TEST(test_position_and_health_counters_are_separate);
  RUN_TEST(test_health_counters_come_only_from_health_fields);
  RUN_TEST(test_health_blocker_states_are_preserved_end_to_end);
  RUN_TEST(test_http_unknown_before_attempt);
  RUN_TEST(test_error_and_health_class_mapping);
  RUN_TEST(test_identity_and_boot_validity);
  return UNITY_END();
}
