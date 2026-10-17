#include "health_report.h"

#include <cstdio>

// ---------------------------------------------------------------------------
// Implementation notes (see health_report.h):
//   * every field is serialized with its OWN validity; an invalid value becomes
//     the literal `unknown`;
//   * the three age states are kept apart (`never` / `unknown` / seconds);
//   * the query never contains a coordinate, secret or a fabricated time;
//   * the module performs NO I/O and NO network/AT work.
// ---------------------------------------------------------------------------

namespace healthreport {

namespace {

const char* kUnknown = "unknown";

bool finiteValue(double v) {
  return (v == v) && (v >= -1.0e9) && (v <= 1.0e9);
}

// Keep only the RFC 3986 unreserved characters; percent-encode the rest.
// `maxInput` truncates the INPUT before encoding, so an over-long reason can
// never make the query unbounded.
std::string urlEncode(const std::string& in, size_t maxInput) {
  static const char* kHex = "0123456789ABCDEF";
  const size_t n = in.size() < maxInput ? in.size() : maxInput;
  std::string out;
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(in[i]);
    const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                      c == '_' || c == '~';
    if (safe) {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0x0F]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

void appendKey(std::string& out, const char* key, const std::string& value) {
  out += '&';
  out += key;
  out += '=';
  out += value;
}

std::string ageText(AgeState state, uint32_t seconds) {
  switch (state) {
    case AgeState::Never:
      return "never";
    case AgeState::Unknown:
      return "unknown";
    case AgeState::Valid:
      return std::to_string(seconds);
  }
  return "unknown";
}

std::string fixed2(double v) {
  char buf[32];
  const int n = std::snprintf(buf, sizeof(buf), "%.2f", v);
  if (n <= 0) {
    return "unknown";
  }
  return std::string(buf);
}

std::string validFixMode(int mode) {
  if (mode < 0 || mode > 3) {
    return "unknown";
  }
  return std::to_string(mode);
}

std::string validSats(int sats) {
  if (sats < 0 || sats > 999) {
    return "unknown";
  }
  return std::to_string(sats);
}

std::string validDop(bool valid, double dop) {
  if (!valid || !finiteValue(dop) || dop <= 0.0) {
    return "unknown";
  }
  return fixed2(dop);
}

std::string validHttp(bool valid, int status) {
  if (!valid || status < 0) {
    return "unknown";
  }
  return std::to_string(status);
}

std::string validBatteryPct(bool valid, int pct) {
  if (!valid || pct < 0 || pct > 100) {
    return "unknown";
  }
  return std::to_string(pct);
}

std::string validBatteryMv(bool valid, int mv) {
  if (!valid || mv <= 0 || mv > 10000) {
    return "unknown";
  }
  return std::to_string(mv);
}

}  // namespace

const char* healthClassText(HealthClass c) {
  switch (c) {
    case HealthClass::Idle:            return "IDLE";
    case HealthClass::GnssNoFix:       return "GNSS_NO_FIX";
    case HealthClass::QualityRejected: return "QUALITY_REJECTED";
    case HealthClass::AnchorPending:   return "ANCHOR_PENDING";
    case HealthClass::Network:         return "NETWORK";
    case HealthClass::Tls:             return "TLS";
    case HealthClass::Http:            return "HTTP";
    case HealthClass::AtDesync:        return "AT_DESYNC";
    case HealthClass::Recovery:        return "RECOVERY";
    case HealthClass::Ok:              return "OK";
    case HealthClass::Unknown:         break;
  }
  return kUnknown;
}

const char* errorClassText(ErrorClass c) {
  switch (c) {
    case ErrorClass::None:    return "none";
    case ErrorClass::Gnss:    return "GNSS";
    case ErrorClass::Network: return "NETWORK";
    case ErrorClass::Http:    return "HTTP";
    case ErrorClass::AtDesync:return "AT_DESYNC";
    case ErrorClass::Storage: return "STORAGE";
    case ErrorClass::Unknown: break;
  }
  return kUnknown;
}

const char* qualityClassText(QualityClass c) {
  switch (c) {
    case QualityClass::None:     return "none";
    case QualityClass::Good:     return "good";
    case QualityClass::Fair:     return "fair";
    case QualityClass::Rejected: return "rejected";
    case QualityClass::Unknown:  break;
  }
  return kUnknown;
}

const char* triStateText(TriState s) {
  switch (s) {
    case TriState::No:  return "0";
    case TriState::Yes: return "1";
    case TriState::Unknown: break;
  }
  return kUnknown;
}

const char* batterySourceText(BatterySource s) {
  switch (s) {
    case BatterySource::None:     return "none";
    case BatterySource::Max17048: return "max17048";
    case BatterySource::Unknown:  break;
  }
  return kUnknown;
}

const char* reportStateText(ReportState s) {
  switch (s) {
    case ReportState::Pending:  return "pending";
    case ReportState::Ok:       return "ok";
    case ReportState::Fail:     return "fail";
    case ReportState::WaitUtc:  return "wait_utc";
    case ReportState::WaitTls:  return "wait_tls";
    case ReportState::Network:  return "network";
    case ReportState::Http:     return "http";
    case ReportState::Disabled:          return "disabled";
    case ReportState::NotConfigured:     return "not_configured";
    case ReportState::InvalidTarget:     return "invalid_target";
    case ReportState::Blocked:           return "blocked";
    case ReportState::PreparationFailed: return "preparation_failed";
    case ReportState::Unknown:  break;
  }
  return kUnknown;
}

bool buildQuery(const Snapshot& s, std::string& out, std::string& reason,
                size_t maxLen) {
  out.clear();
  reason.clear();

  if (s.id.empty()) {
    reason = "snapshot id is empty";
    return false;
  }
  if (s.id.size() > kMaxIdLen) {
    reason = "snapshot id is too long";
    return false;
  }
  if (s.firmware.empty()) {
    reason = "snapshot firmware is empty";
    return false;
  }
  if (s.firmware.size() > kMaxFirmwareLen) {
    reason = "snapshot firmware is too long";
    return false;
  }

  const size_t cap = (maxLen == 0) ? kMaxQueryLen : maxLen;
  std::string q;
  q.reserve(384);

  q += "v=";
  q += std::to_string(static_cast<unsigned>(kSchemaVersion));
  appendKey(q, "id", urlEncode(s.id, kMaxIdLen));
  appendKey(q, "fw", urlEncode(s.firmware, kMaxFirmwareLen));
  appendKey(q, "boot", s.bootValid ? std::to_string(s.bootCount) : kUnknown);
  appendKey(q, "up", s.uptimeValid ? std::to_string(s.uptimeMs) : kUnknown);
  appendKey(q, "utc",
            (s.utcValid && s.utcEpoch != 0) ? std::to_string(s.utcEpoch)
                                            : kUnknown);
  appendKey(q, "utc_proj",
            ((s.utcValid && s.utcEpoch != 0) && s.utcProjected) ? "1" : "0");
  appendKey(q, "health", healthClassText(s.health));
  appendKey(q, "hreason",
            s.healthReason.empty()
                ? std::string(kUnknown)
                : urlEncode(s.healthReason, kMaxReasonLen));
  appendKey(q, "err", errorClassText(s.error));
  appendKey(q, "qc", s.qualityValid ? qualityClassText(s.quality) : kUnknown);
  appendKey(q, "fix",
            s.fixModeValid ? validFixMode(s.fixMode) : std::string(kUnknown));
  appendKey(q, "sats",
            s.satsValid ? validSats(s.sats) : std::string(kUnknown));
  appendKey(q, "hdop", validDop(s.hdopValid, s.hdop));
  appendKey(q, "pdop", validDop(s.pdopValid, s.pdop));
  appendKey(q, "fix_age_s", ageText(s.fixAge, s.fixAgeSec));
  appendKey(q, "send_age_s", ageText(s.sendAge, s.sendAgeSec));
  appendKey(q, "net_age_s", ageText(s.netAge, s.netAgeSec));
  appendKey(q, "tls_age_s", ageText(s.tlsAge, s.tlsAgeSec));
  appendKey(q, "q", std::to_string(s.queueDepth));
  appendKey(q, "qp", std::to_string(s.queuePushed));
  appendKey(q, "qs", std::to_string(s.queueSent));
  appendKey(q, "qd", std::to_string(s.queueDropped));
  appendKey(q, "att", std::to_string(s.attempts));
  appendKey(q, "sent", std::to_string(s.successes));
  appendKey(q, "fail", std::to_string(s.failures));
  appendKey(q, "http", validHttp(s.httpValid, s.lastHttpStatus));
  appendKey(q, "net", triStateText(s.netReady));
  appendKey(q, "nm",
            s.netOutcome.empty() ? std::string(kUnknown)
                                 : urlEncode(s.netOutcome, kMaxReasonLen));
  appendKey(q, "tls", triStateText(s.tlsVerified));
  appendKey(q, "hr", reportStateText(s.reportState));
  appendKey(q, "hr_att", std::to_string(s.reportAttempts));
  appendKey(q, "hr_sent", std::to_string(s.reportSuccesses));
  appendKey(q, "hr_fail", std::to_string(s.reportFailures));
  appendKey(q, "hr_last", validHttp(s.reportHttpValid, s.lastReportHttpStatus));
  appendKey(q, "batt", batterySourceText(s.batterySource));
  appendKey(q, "bpct", validBatteryPct(s.batteryPctValid, s.batteryPct));
  appendKey(q, "bmv", validBatteryMv(s.batteryMvValid, s.batteryMv));

  if (q.size() > cap) {
    reason = "health query exceeds max length";
    return false;
  }
  out = q;
  reason = "health query built";
  return true;
}

}  // namespace healthreport
