#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// ---------------------------------------------------------------------------
// COORDINATE-FREE HEALTH SNAPSHOT + QUERY SERIALIZER (Arduino-free).
//
// This module ONLY holds a snapshot of the device's health and turns it into a
// bounded `key=value&...` query string. It has NO HTTP/AT code and is NOT yet
// wired into the tracker. The caller supplies every value AND its validity:
// this module never manufactures a value, a time, a position or a battery
// reading.
//
// Rules encoded here:
//   * NO latitude/longitude/altitude/speed/bearing field exists. The snapshot
//     cannot carry a position even by accident.
//   * NO secret/token field exists. `id` is the tracker identity, NOT an
//     authentication credential; live authentication is a separate requirement.
//   * UNKNOWN is explicit: an invalid value is serialized as the literal
//     `unknown`, never as 0 or -1.
//   * MEASUREMENT AGE has THREE states, kept apart on purpose:
//       Never   - no accepted measurement/send has ever happened;
//       Unknown - one has happened, but no trusted reference allows an age;
//       Valid   - the age in seconds is known (0 is a valid age).
//   * UTC is serialized only when the caller marks it valid; otherwise
//     `utc=unknown&utc_proj=0`. A projected UTC is flagged with `utc_proj=1`.
//   * A query is rejected (empty output + reason) when the id/firmware is
//     empty or too long, or when the query would exceed the caller's byte cap.
// ---------------------------------------------------------------------------

namespace healthreport {

constexpr uint8_t kSchemaVersion = 1;
constexpr size_t  kMaxQueryLen   = 512;
constexpr size_t  kMaxIdLen      = 64;
constexpr size_t  kMaxFirmwareLen = 64;
constexpr size_t  kMaxReasonLen  = 64;

// The blocker class of the POSITION path (coordinate-free). The text tokens are
// stable and match the tracker's console health class names.
enum class HealthClass : uint8_t {
  Unknown = 0,
  Idle,
  GnssNoFix,
  QualityRejected,
  AnchorPending,
  Network,
  Tls,
  Http,
  AtDesync,
  Recovery,
  Ok,
};

// The last error class of the POSITION path.
enum class ErrorClass : uint8_t {
  Unknown = 0,
  None,
  Gnss,
  Network,
  Http,
  AtDesync,
  Storage,
};

// The quality label of the LAST parsed measurement. This is a policy label,
// never a metre accuracy. `Unknown` means no valid label is available.
enum class QualityClass : uint8_t { Unknown = 0, None, Good, Fair, Rejected };

// A three-state flag: "not measured yet" is NOT the same as "measured false".
enum class TriState : uint8_t { Unknown = 0, No, Yes };

// The validity of an age value. See the module note above.
enum class AgeState : uint8_t { Never = 0, Unknown, Valid };

enum class BatterySource : uint8_t { Unknown = 0, None, Max17048 };

// The health report's OWN transport state (separate from the position error).
enum class ReportState : uint8_t {
  Unknown = 0,
  Pending,
  Ok,
  Fail,
  WaitUtc,
  WaitTls,
  Network,
  Http,
  // BLOCKER states reported by the tracker. They are preserved end-to-end and
  // are NEVER collapsed to `unknown`.
  Disabled,
  NotConfigured,
  InvalidTarget,
  Blocked,
  PreparationFailed,
};

struct Snapshot {
  // Identity (NOT authentication).
  std::string id;
  std::string firmware;  // short build stamp; never a path/secret

  bool     bootValid = false;
  uint32_t bootCount = 0;
  bool     uptimeValid = false;
  uint32_t uptimeMs = 0;

  // Trusted/projected UTC. `utcValid == false` means "unknown".
  bool     utcValid = false;
  uint32_t utcEpoch = 0;
  bool     utcProjected = false;

  HealthClass health = HealthClass::Unknown;
  std::string healthReason;          // short, coordinate-free; may be empty
  ErrorClass  error = ErrorClass::Unknown;

  // Quality label of the LAST parsed measurement. The label is valid ONLY when
  // qualityValid is true; an unavailable/unknown class is never guessed.
  bool qualityValid = false;
  QualityClass quality = QualityClass::Unknown;

  // Last parsed GNSS measurement (coordinate-free). Each field has its OWN
  // validity; a missing/unrecognised field is NOT a measured 0.
  bool fixModeValid = false;
  int  fixMode = -1;
  bool satsValid = false;
  int  sats = -1;                    // REPORTED count, never "used"
  bool hdopValid = false;
  double hdop = -1.0;                // DOP, never a metre accuracy
  bool pdopValid = false;
  double pdop = -1.0;

  // Age of the last QUALITY-ACCEPTED measurement, and of the last HTTP-200
  // position send. `Never`/`Unknown`/`Valid` are distinct.
  AgeState fixAge = AgeState::Never;
  uint32_t fixAgeSec = 0;
  AgeState sendAge = AgeState::Never;
  uint32_t sendAgeSec = 0;

  // Age of the last network observation and of the last TLS observation.
  // `Never`/`Unknown`/`Valid` are distinct; an unobserved age is never 0.
  AgeState netAge = AgeState::Never;
  uint32_t netAgeSec = 0;
  AgeState tlsAge = AgeState::Never;
  uint32_t tlsAgeSec = 0;

  // Recording queue / send counters (0 is a real counter value).
  uint32_t queueDepth = 0;
  uint32_t queuePushed = 0;
  uint32_t queueSent = 0;
  uint32_t queueDropped = 0;
  uint32_t attempts = 0;
  uint32_t successes = 0;
  uint32_t failures = 0;

  // Last position HTTP status. `httpValid == false` means no attempt.
  bool httpValid = false;
  int  lastHttpStatus = -1;

  TriState netReady = TriState::Unknown;
  std::string netOutcome;            // short, APN-value-free
  TriState tlsVerified = TriState::Unknown;

  // Health report transport state and counters.
  ReportState reportState = ReportState::Unknown;
  uint32_t reportAttempts = 0;
  uint32_t reportSuccesses = 0;
  uint32_t reportFailures = 0;
  bool reportHttpValid = false;
  int  lastReportHttpStatus = -1;

  // Battery gauge. No driver is provided here; the caller sets these only when
  // a real gauge read succeeded. No voltage->percent and no remaining time.
  BatterySource batterySource = BatterySource::Unknown;
  bool batteryPctValid = false;
  int  batteryPct = 0;               // 0..100 only when valid
  bool batteryMvValid = false;
  int  batteryMv = 0;                // mV only when valid
};

const char* healthClassText(HealthClass c);
const char* errorClassText(ErrorClass c);
const char* qualityClassText(QualityClass c);
const char* triStateText(TriState s);
const char* batterySourceText(BatterySource s);
const char* reportStateText(ReportState s);

// Builds the query WITHOUT a leading '?'. The result is bounded by `maxLen`
// (default kMaxQueryLen). On failure `out` is empty and `reason` says why.
// The id and firmware must be non-empty and within kMaxIdLen/kMaxFirmwareLen.
bool buildQuery(const Snapshot& s, std::string& out, std::string& reason,
                size_t maxLen = kMaxQueryLen);

}  // namespace healthreport
