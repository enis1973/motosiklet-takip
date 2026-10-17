// ---------------------------------------------------------------------------
// Hardware-free tests for the COORDINATE-FREE HEALTH SNAPSHOT serializer.
//
// Run with:  pio test -e native -f test_health
//
// Covered:
//   * the query carries the contracted fields and NO position/secret field;
//   * UNKNOWN is explicit (never 0/-1);
//   * age has THREE states: never / unknown / valid (0 is a valid age);
//   * URL encoding + bounded reason/query length;
//   * empty/over-long identity is rejected;
//   * battery values are unknown unless a valid gauge read is supplied;
//   * tri-state flags and the health report's own transport state;
//   * validity wins over a supplied value.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <string>

#include "health_report.h"

namespace hr = healthreport;

namespace {

using hr::AgeState;
using hr::BatterySource;
using hr::ErrorClass;
using hr::HealthClass;
using hr::QualityClass;
using hr::ReportState;
using hr::Snapshot;
using hr::TriState;

Snapshot baseSnapshot() {
  Snapshot s;
  s.id = "tuareg660-01";
  s.firmware = "Oct 16 2026 19:39:16";
  s.bootValid = true;
  s.bootCount = 28;
  s.uptimeValid = true;
  s.uptimeMs = 123456;
  s.utcValid = true;
  s.utcEpoch = 1792227405;
  s.utcProjected = true;
  s.health = HealthClass::GnssNoFix;
  s.healthReason = "no valid GNSS fix/UTC yet";
  s.error = ErrorClass::Gnss;
  s.qualityValid = true;
  s.quality = QualityClass::Good;
  s.fixModeValid = true;
  s.fixMode = 3;
  s.satsValid = true;
  s.sats = 36;
  s.hdopValid = true;
  s.hdop = 1.3;
  s.pdopValid = true;
  s.pdop = 1.7;
  s.fixAge = AgeState::Valid;
  s.fixAgeSec = 12;
  s.sendAge = AgeState::Valid;
  s.sendAgeSec = 40;
  s.netAge = AgeState::Valid;
  s.netAgeSec = 7;
  s.tlsAge = AgeState::Valid;
  s.tlsAgeSec = 9;
  s.queueDepth = 0;
  s.queuePushed = 7;
  s.queueSent = 5;
  s.queueDropped = 0;
  s.attempts = 5;
  s.successes = 5;
  s.failures = 0;
  s.httpValid = true;
  s.lastHttpStatus = 200;
  s.netReady = TriState::Yes;
  s.netOutcome = "READY";
  s.tlsVerified = TriState::Yes;
  s.reportState = ReportState::WaitUtc;
  s.reportAttempts = 4;
  s.reportSuccesses = 3;
  s.reportFailures = 1;
  s.reportHttpValid = true;
  s.lastReportHttpStatus = 503;
  s.batterySource = BatterySource::Max17048;
  s.batteryPctValid = true;
  s.batteryPct = 57;
  s.batteryMvValid = true;
  s.batteryMv = 3987;
  return s;
}

bool has(const std::string& query, const char* token) {
  return query.find(token) != std::string::npos;
}

void assertNoPositionOrSecret(const std::string& q) {
  TEST_ASSERT_FALSE(has(q, "lat="));
  TEST_ASSERT_FALSE(has(q, "lon="));
  TEST_ASSERT_FALSE(has(q, "latitude"));
  TEST_ASSERT_FALSE(has(q, "longitude"));
  TEST_ASSERT_FALSE(has(q, "altitude="));
  TEST_ASSERT_FALSE(has(q, "speed="));
  TEST_ASSERT_FALSE(has(q, "bearing="));
  TEST_ASSERT_FALSE(has(q, "token="));
  TEST_ASSERT_FALSE(has(q, "secret="));
  TEST_ASSERT_FALSE(has(q, "password="));
}

void test_core_fields_and_no_position() {
  Snapshot s = baseSnapshot();
  std::string q;
  std::string reason;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_EQUAL_STRING("health query built", reason.c_str());
  TEST_ASSERT_TRUE(q.size() <= hr::kMaxQueryLen);

  TEST_ASSERT_TRUE(has(q, "v=1"));
  TEST_ASSERT_TRUE(has(q, "id=tuareg660-01"));
  TEST_ASSERT_TRUE(has(q, "fw=Oct%2016%202026%2019%3A39%3A16"));
  TEST_ASSERT_TRUE(has(q, "boot=28"));
  TEST_ASSERT_TRUE(has(q, "up=123456"));
  TEST_ASSERT_TRUE(has(q, "utc=1792227405"));
  TEST_ASSERT_TRUE(has(q, "utc_proj=1"));
  TEST_ASSERT_TRUE(has(q, "health=GNSS_NO_FIX"));
  TEST_ASSERT_TRUE(has(q, "hreason=no%20valid%20GNSS%20fix%2FUTC%20yet"));
  TEST_ASSERT_TRUE(has(q, "err=GNSS"));
  TEST_ASSERT_TRUE(has(q, "qc=good"));
  TEST_ASSERT_TRUE(has(q, "fix=3"));
  TEST_ASSERT_TRUE(has(q, "sats=36"));
  TEST_ASSERT_TRUE(has(q, "hdop=1.30"));
  TEST_ASSERT_TRUE(has(q, "pdop=1.70"));
  TEST_ASSERT_TRUE(has(q, "fix_age_s=12"));
  TEST_ASSERT_TRUE(has(q, "send_age_s=40"));
  TEST_ASSERT_TRUE(has(q, "net_age_s=7"));
  TEST_ASSERT_TRUE(has(q, "tls_age_s=9"));
  TEST_ASSERT_TRUE(has(q, "q=0"));
  TEST_ASSERT_TRUE(has(q, "qp=7"));
  TEST_ASSERT_TRUE(has(q, "qs=5"));
  TEST_ASSERT_TRUE(has(q, "qd=0"));
  TEST_ASSERT_TRUE(has(q, "att=5"));
  TEST_ASSERT_TRUE(has(q, "sent=5"));
  TEST_ASSERT_TRUE(has(q, "fail=0"));
  TEST_ASSERT_TRUE(has(q, "http=200"));
  TEST_ASSERT_TRUE(has(q, "net=1"));
  TEST_ASSERT_TRUE(has(q, "nm=READY"));
  TEST_ASSERT_TRUE(has(q, "tls=1"));
  TEST_ASSERT_TRUE(has(q, "hr=wait_utc"));
  TEST_ASSERT_TRUE(has(q, "hr_att=4"));
  TEST_ASSERT_TRUE(has(q, "hr_sent=3"));
  TEST_ASSERT_TRUE(has(q, "hr_fail=1"));
  TEST_ASSERT_TRUE(has(q, "hr_last=503"));
  TEST_ASSERT_TRUE(has(q, "batt=max17048"));
  TEST_ASSERT_TRUE(has(q, "bpct=57"));
  TEST_ASSERT_TRUE(has(q, "bmv=3987"));
  assertNoPositionOrSecret(q);
}

void test_unknowns_are_explicit_and_not_zero() {
  Snapshot s;
  s.id = "tuareg660-01";
  s.firmware = "build-x";
  std::string q;
  std::string reason;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));

  TEST_ASSERT_TRUE(has(q, "boot=unknown"));
  TEST_ASSERT_TRUE(has(q, "up=unknown"));
  TEST_ASSERT_TRUE(has(q, "utc=unknown"));
  TEST_ASSERT_TRUE(has(q, "utc_proj=0"));
  TEST_ASSERT_TRUE(has(q, "health=unknown"));
  TEST_ASSERT_TRUE(has(q, "hreason=unknown"));
  TEST_ASSERT_TRUE(has(q, "err=unknown"));
  TEST_ASSERT_TRUE(has(q, "qc=unknown"));
  TEST_ASSERT_TRUE(has(q, "fix=unknown"));
  TEST_ASSERT_TRUE(has(q, "sats=unknown"));
  TEST_ASSERT_TRUE(has(q, "hdop=unknown"));
  TEST_ASSERT_TRUE(has(q, "pdop=unknown"));
  TEST_ASSERT_TRUE(has(q, "fix_age_s=never"));
  TEST_ASSERT_TRUE(has(q, "send_age_s=never"));
  TEST_ASSERT_TRUE(has(q, "net_age_s=never"));
  TEST_ASSERT_TRUE(has(q, "tls_age_s=never"));
  TEST_ASSERT_TRUE(has(q, "http=unknown"));
  TEST_ASSERT_TRUE(has(q, "net=unknown"));
  TEST_ASSERT_TRUE(has(q, "nm=unknown"));
  TEST_ASSERT_TRUE(has(q, "tls=unknown"));
  TEST_ASSERT_TRUE(has(q, "hr=unknown"));
  TEST_ASSERT_TRUE(has(q, "hr_att=0"));
  TEST_ASSERT_TRUE(has(q, "hr_sent=0"));
  TEST_ASSERT_TRUE(has(q, "hr_fail=0"));
  TEST_ASSERT_TRUE(has(q, "hr_last=unknown"));
  TEST_ASSERT_TRUE(has(q, "batt=unknown"));
  TEST_ASSERT_TRUE(has(q, "bpct=unknown"));
  TEST_ASSERT_TRUE(has(q, "bmv=unknown"));

  TEST_ASSERT_FALSE(has(q, "boot=0"));
  TEST_ASSERT_FALSE(has(q, "up=0"));
  TEST_ASSERT_FALSE(has(q, "http=-1"));
  TEST_ASSERT_FALSE(has(q, "batt=none"));
  assertNoPositionOrSecret(q);
}

void test_age_states_are_distinct() {
  Snapshot s = baseSnapshot();

  s.fixAge = AgeState::Never;
  s.sendAge = AgeState::Unknown;
  s.netAge = AgeState::Unknown;
  s.tlsAge = AgeState::Never;
  std::string q;
  std::string reason;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "fix_age_s=never"));
  TEST_ASSERT_TRUE(has(q, "send_age_s=unknown"));
  TEST_ASSERT_TRUE(has(q, "net_age_s=unknown"));
  TEST_ASSERT_TRUE(has(q, "tls_age_s=never"));

  // A valid age of ZERO is a real measurement, not "never"/"unknown".
  s.fixAge = AgeState::Valid;
  s.fixAgeSec = 0;
  s.sendAge = AgeState::Valid;
  s.sendAgeSec = 0;
  s.netAge = AgeState::Valid;
  s.netAgeSec = 0;
  s.tlsAge = AgeState::Valid;
  s.tlsAgeSec = 0;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "fix_age_s=0"));
  TEST_ASSERT_TRUE(has(q, "send_age_s=0"));
  TEST_ASSERT_TRUE(has(q, "net_age_s=0"));
  TEST_ASSERT_TRUE(has(q, "tls_age_s=0"));
  TEST_ASSERT_FALSE(has(q, "fix_age_s=never"));
  TEST_ASSERT_FALSE(has(q, "send_age_s=never"));

  s.sendAgeSec = 5;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "send_age_s=5"));
}

void test_url_encoding_and_bounded_reason() {
  Snapshot s = baseSnapshot();
  s.id = "tuareg 660/01";
  s.healthReason = "hdop & pdop";
  s.netOutcome = "NO PDP DEFINED";

  std::string q;
  std::string reason;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "id=tuareg%20660%2F01"));
  TEST_ASSERT_TRUE(has(q, "hreason=hdop%20%26%20pdop"));
  TEST_ASSERT_TRUE(has(q, "nm=NO%20PDP%20DEFINED"));
  TEST_ASSERT_FALSE(has(q, "hreason=hdop & pdop"));

  // A long reason is truncated BEFORE encoding; the query stays bounded.
  s.healthReason.assign(200, 'x');
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(q.size() <= hr::kMaxQueryLen);
  assertNoPositionOrSecret(q);
}

void test_rejects_invalid_identity_or_length() {
  Snapshot s;
  s.firmware = "build-x";
  std::string q;
  std::string reason;
  TEST_ASSERT_FALSE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_EQUAL_STRING("snapshot id is empty", reason.c_str());
  TEST_ASSERT_TRUE(q.empty());

  s.id = "tuareg660-01";
  s.firmware.clear();
  TEST_ASSERT_FALSE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_EQUAL_STRING("snapshot firmware is empty", reason.c_str());

  s.firmware = "build-x";
  s.id.assign(hr::kMaxIdLen + 1, 'a');
  TEST_ASSERT_FALSE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_EQUAL_STRING("snapshot id is too long", reason.c_str());

  s.id = "tuareg660-01";
  s.firmware.assign(hr::kMaxFirmwareLen + 1, 'f');
  TEST_ASSERT_FALSE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_EQUAL_STRING("snapshot firmware is too long", reason.c_str());

  s = baseSnapshot();
  TEST_ASSERT_FALSE(hr::buildQuery(s, q, reason, 40));
  TEST_ASSERT_EQUAL_STRING("health query exceeds max length", reason.c_str());
  TEST_ASSERT_TRUE(q.empty());

  // maxLen == 0 means the documented default cap.
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason, 0));
  TEST_ASSERT_TRUE(q.size() <= hr::kMaxQueryLen);
}

void test_battery_unknown_and_valid() {
  Snapshot s = baseSnapshot();
  std::string q;
  std::string reason;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "batt=max17048"));
  TEST_ASSERT_TRUE(has(q, "bpct=57"));
  TEST_ASSERT_TRUE(has(q, "bmv=3987"));
  TEST_ASSERT_FALSE(has(q, "remaining"));

  // Out-of-range readings are UNKNOWN, not clamped/invented.
  s.batteryPctValid = true;
  s.batteryPct = 101;
  s.batteryMvValid = true;
  s.batteryMv = -5;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "bpct=unknown"));
  TEST_ASSERT_TRUE(has(q, "bmv=unknown"));

  s.batterySource = BatterySource::None;
  s.batteryPctValid = false;
  s.batteryMvValid = false;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "batt=none"));
  TEST_ASSERT_TRUE(has(q, "bpct=unknown"));
  TEST_ASSERT_TRUE(has(q, "bmv=unknown"));
  TEST_ASSERT_FALSE(has(q, "remaining"));
}

void test_tri_state_and_report_state() {
  Snapshot s = baseSnapshot();
  s.netReady = TriState::No;
  s.tlsVerified = TriState::Unknown;
  s.reportState = ReportState::WaitUtc;
  s.httpValid = true;
  s.lastHttpStatus = 0;              // a REAL transport failure status
  s.reportHttpValid = true;
  s.lastReportHttpStatus = 204;

  std::string q;
  std::string reason;
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "net=0"));
  TEST_ASSERT_TRUE(has(q, "tls=unknown"));
  TEST_ASSERT_TRUE(has(q, "hr=wait_utc"));
  TEST_ASSERT_TRUE(has(q, "http=0"));
  TEST_ASSERT_TRUE(has(q, "hr_last=204"));

  s.netReady = TriState::Yes;
  s.tlsVerified = TriState::Yes;
  s.reportState = ReportState::Ok;
  s.httpValid = false;
  s.lastHttpStatus = 200;            // must be ignored: validity wins
  s.reportHttpValid = false;
  s.lastReportHttpStatus = 204;      // must be ignored too
  s.fixModeValid = false;
  s.fixMode = 3;                     // must be ignored too
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "net=1"));
  TEST_ASSERT_TRUE(has(q, "tls=1"));
  TEST_ASSERT_TRUE(has(q, "hr=ok"));
  TEST_ASSERT_TRUE(has(q, "http=unknown"));
  TEST_ASSERT_TRUE(has(q, "hr_last=unknown"));
  TEST_ASSERT_TRUE(has(q, "fix=unknown"));

  s.health = HealthClass::QualityRejected;
  s.error = ErrorClass::Http;
  s.netOutcome = "NO_PDP_DEFINED";
  TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
  TEST_ASSERT_TRUE(has(q, "health=QUALITY_REJECTED"));
  TEST_ASSERT_TRUE(has(q, "err=HTTP"));
  TEST_ASSERT_TRUE(has(q, "nm=NO_PDP_DEFINED"));
}

void test_class_text_tokens() {
  TEST_ASSERT_EQUAL_STRING("unknown", hr::healthClassText(HealthClass::Unknown));
  TEST_ASSERT_EQUAL_STRING("IDLE", hr::healthClassText(HealthClass::Idle));
  TEST_ASSERT_EQUAL_STRING("QUALITY_REJECTED",
                           hr::healthClassText(HealthClass::QualityRejected));
  TEST_ASSERT_EQUAL_STRING("AT_DESYNC",
                           hr::healthClassText(HealthClass::AtDesync));
  TEST_ASSERT_EQUAL_STRING("none", hr::errorClassText(ErrorClass::None));
  TEST_ASSERT_EQUAL_STRING("STORAGE",
                           hr::errorClassText(ErrorClass::Storage));
  TEST_ASSERT_EQUAL_STRING("good", hr::qualityClassText(QualityClass::Good));
  TEST_ASSERT_EQUAL_STRING("fair", hr::qualityClassText(QualityClass::Fair));
  TEST_ASSERT_EQUAL_STRING("rejected",
                           hr::qualityClassText(QualityClass::Rejected));
  TEST_ASSERT_EQUAL_STRING("none", hr::qualityClassText(QualityClass::None));
  TEST_ASSERT_EQUAL_STRING("unknown",
                           hr::qualityClassText(QualityClass::Unknown));
  TEST_ASSERT_EQUAL_STRING("0", hr::triStateText(TriState::No));
  TEST_ASSERT_EQUAL_STRING("1", hr::triStateText(TriState::Yes));
  TEST_ASSERT_EQUAL_STRING("unknown", hr::triStateText(TriState::Unknown));
  TEST_ASSERT_EQUAL_STRING("max17048",
                           hr::batterySourceText(BatterySource::Max17048));
  TEST_ASSERT_EQUAL_STRING("wait_tls",
                           hr::reportStateText(ReportState::WaitTls));
}

// BLOCKER states must survive serializer round-trip (never collapse to unknown).
static void test_report_state_blockers_round_trip() {
  const struct {
    hr::ReportState state;
    const char* token;
  } cases[] = {
      {hr::ReportState::Disabled, "disabled"},
      {hr::ReportState::NotConfigured, "not_configured"},
      {hr::ReportState::InvalidTarget, "invalid_target"},
      {hr::ReportState::Blocked, "blocked"},
      {hr::ReportState::PreparationFailed, "preparation_failed"},
  };
  for (const auto& c : cases) {
    TEST_ASSERT_EQUAL_STRING(c.token, hr::reportStateText(c.state));
    hr::Snapshot s;
    s.id = "tuareg660-01";
    s.firmware = "test-build";
    s.reportState = c.state;
    std::string q;
    std::string reason;
    TEST_ASSERT_TRUE(hr::buildQuery(s, q, reason));
    TEST_ASSERT_TRUE(q.find(std::string("hr=") + c.token) != std::string::npos);
  }
}

}  // namespace

void setUp(void) {}
void tearDown(void) {}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_report_state_blockers_round_trip);
  RUN_TEST(test_core_fields_and_no_position);
  RUN_TEST(test_unknowns_are_explicit_and_not_zero);
  RUN_TEST(test_age_states_are_distinct);
  RUN_TEST(test_url_encoding_and_bounded_reason);
  RUN_TEST(test_rejects_invalid_identity_or_length);
  RUN_TEST(test_battery_unknown_and_valid);
  RUN_TEST(test_tri_state_and_report_state);
  RUN_TEST(test_class_text_tokens);
  return UNITY_END();
}
