#include "health_snapshot.h"

#include "tracker.h"

// ---------------------------------------------------------------------------
// Implementation notes (see health_snapshot.h):
//   * this is a PURE mapping: no AT/HTTP, no scheduling, no policy change;
//   * cached net/TLS booleans are NEVER mapped: only a real, completed
//     observation recorded in Status may become Yes/No, and an inconclusive one
//     stays Unknown. The observation's monotonic time becomes net_age_s/tls_age_s;
//   * the last parsed measurement's field validity and quality label are kept
//     separate from the last ACCEPTED fix time;
//   * health-report counters come ONLY from the health fields.
// ---------------------------------------------------------------------------

namespace healthreport {

namespace {

HealthClass healthClassFromText(const std::string& text) {
  if (text == "IDLE") return HealthClass::Idle;
  if (text == "GNSS_NO_FIX") return HealthClass::GnssNoFix;
  if (text == "QUALITY_REJECTED") return HealthClass::QualityRejected;
  if (text == "ANCHOR_PENDING") return HealthClass::AnchorPending;
  if (text == "NETWORK") return HealthClass::Network;
  if (text == "TLS") return HealthClass::Tls;
  if (text == "HTTP") return HealthClass::Http;
  if (text == "AT_DESYNC") return HealthClass::AtDesync;
  if (text == "RECOVERY") return HealthClass::Recovery;
  if (text == "OK") return HealthClass::Ok;
  return HealthClass::Unknown;
}

ErrorClass errorClassFromText(const std::string& text, uint32_t successes) {
  if (text == "NONE") return ErrorClass::None;
  if (text == "GNSS") return ErrorClass::Gnss;
  if (text == "NETWORK") return ErrorClass::Network;
  if (text == "HTTP") return ErrorClass::Http;
  if (text == "AT_DESYNC") return ErrorClass::AtDesync;
  if (text == "STORAGE") return ErrorClass::Storage;
  if (text.empty()) {
    // An empty class means "no current error" only after a successful send;
    // before any success the state was never observed -> Unknown.
    return successes > 0u ? ErrorClass::None : ErrorClass::Unknown;
  }
  return ErrorClass::Unknown;
}

ReportState reportStateFromText(const std::string& text) {
  if (text == "pending") return ReportState::Pending;
  if (text == "ok") return ReportState::Ok;
  if (text == "fail") return ReportState::Fail;
  if (text == "wait_utc") return ReportState::WaitUtc;
  if (text == "wait_tls") return ReportState::WaitTls;
  if (text == "network") return ReportState::Network;
  if (text == "http") return ReportState::Http;
  // BLOCKER states are preserved, never collapsed into Unknown.
  if (text == "disabled") return ReportState::Disabled;
  if (text == "not_configured") return ReportState::NotConfigured;
  if (text == "invalid_target") return ReportState::InvalidTarget;
  if (text == "blocked") return ReportState::Blocked;
  if (text == "preparation_failed") return ReportState::PreparationFailed;
  return ReportState::Unknown;
}

QualityClass qualityClassFromStatus(bool valid, int cls) {
  if (!valid) {
    return QualityClass::Unknown;
  }
  switch (cls) {
    case 0: return QualityClass::Good;
    case 1: return QualityClass::Fair;
    case 2: return QualityClass::Rejected;
    case 3: return QualityClass::None;
    default: return QualityClass::Unknown;
  }
}

void assignAge(AgeState& state, uint32_t& seconds, bool hasEvent, bool hasRef,
               uint32_t nowEpoch, uint32_t eventEpoch) {
  seconds = 0;
  if (!hasEvent) {
    state = AgeState::Never;
    return;
  }
  if (!hasRef || eventEpoch == 0 || nowEpoch < eventEpoch) {
    // The event happened, but an age cannot be measured (no trusted reference
    // or a future timestamp). Do not fabricate 0.
    state = AgeState::Unknown;
    return;
  }
  state = AgeState::Valid;
  seconds = nowEpoch - eventEpoch;
}

// Age from a MONOTONIC observation time. `0` is a valid age; with no observation
// the state stays Never (never a fabricated 0). The subtraction is unsigned, so
// a millis() wrap is handled.
void assignAgeMs(AgeState& state, uint32_t& seconds, bool hasEvent,
                 uint32_t nowMs, uint32_t eventMs) {
  seconds = 0;
  if (!hasEvent) {
    state = AgeState::Never;
    return;
  }
  seconds = static_cast<uint32_t>(nowMs - eventMs) / 1000u;
  state = AgeState::Valid;
}

}  // namespace

Snapshot snapshotFromTracker(const tracker::Status& st,
                             const SourceIdentity& src,
                             uint32_t nowMs) {
  Snapshot s;
  s.id = src.id;
  s.firmware = src.firmware;
  s.bootValid = src.bootValid;
  s.bootCount = src.bootCount;
  s.uptimeValid = true;
  s.uptimeMs = nowMs;

  uint32_t projectedNow = 0;
  if (st.haveReference && st.refEpoch != 0) {
    projectedNow = trackpolicy::projectEpoch(st.refEpoch, st.refMs, nowMs);
  }
  if (projectedNow != 0) {
    s.utcValid = true;
    s.utcEpoch = projectedNow;
    s.utcProjected = true;
  }

  s.health = healthClassFromText(st.healthClass);
  s.healthReason = st.healthReason;
  s.error = errorClassFromText(st.lastErrorClass, st.successCount);

  // LAST PARSED measurement (all fields keep their own validity).
  s.fixModeValid = st.lastFixModeValid;
  s.fixMode = st.lastFixMode;
  s.satsValid = st.lastSatsValid;
  s.sats = st.lastSats;
  s.hdopValid = st.lastHdopValid;
  s.hdop = st.lastHdop;
  s.pdopValid = st.lastPdopValid;
  s.pdop = st.lastPdop;
  s.qualityValid = st.lastQualityValid;
  s.quality = qualityClassFromStatus(st.lastQualityValid, st.lastQualityClass);

  assignAge(s.fixAge, s.fixAgeSec, st.lastFixEpoch != 0,
            projectedNow != 0, projectedNow, st.lastFixEpoch);
  assignAge(s.sendAge, s.sendAgeSec,
            st.hasAcceptedSend || st.successCount > 0u,
            projectedNow != 0, projectedNow, st.lastHttpEpoch);

  // POSITION queue/send counters (kept separate from health-report counters).
  s.queueDepth = static_cast<uint32_t>(st.queue.count);
  s.queuePushed = st.queue.pushed;
  s.queueSent = st.queueSent;
  s.queueDropped = st.queue.dropped;
  s.attempts = st.attemptCount;
  s.successes = st.successCount;
  s.failures = st.httpFailures;
  s.httpValid = (st.attemptCount > 0u && st.lastHttpStatus >= 0);
  s.lastHttpStatus = st.lastHttpStatus;

  // NETWORK / TLS: the CACHED `netReady`/`contextVerified` booleans are NOT
  // evidence. Only a real, completed observation recorded in Status counts; an
  // inconclusive or failed verification stays Unknown and is never presented as
  // "no network" or "TLS invalid". The age tells the caller how old that
  // observation is (history vs. current state stay separate).
  if (st.hasNetObservation && st.lastNetObservationKnown) {
    s.netReady = st.lastNetObservedReady ? TriState::Yes : TriState::No;
    s.netOutcome = st.lastNetOutcome;  // short, APN-value-free
  } else {
    s.netReady = TriState::Unknown;
    s.netOutcome.clear();
  }
  if (st.hasTlsObservation && st.lastTlsObservationKnown) {
    s.tlsVerified = st.lastTlsObservedVerified ? TriState::Yes : TriState::No;
  } else {
    s.tlsVerified = TriState::Unknown;
  }
  assignAgeMs(s.netAge, s.netAgeSec, st.hasNetObservation, nowMs,
              st.lastNetObservationMs);
  assignAgeMs(s.tlsAge, s.tlsAgeSec, st.hasTlsObservation, nowMs,
              st.lastTlsObservationMs);

  // Health-report transport counters are SEPARATE from the position counters and
  // are never derived from them. No health request exists yet, so these remain
  // 0/false with an unknown state.
  s.reportState = reportStateFromText(st.healthReportState);
  s.reportAttempts = st.healthReportAttempts;
  s.reportSuccesses = st.healthReportSuccesses;
  s.reportFailures = st.healthReportFailures;
  s.reportHttpValid =
      st.hasHealthReportAttempt && st.lastHealthReportHttpStatus >= 0;
  s.lastReportHttpStatus =
      s.reportHttpValid ? st.lastHealthReportHttpStatus : -1;

  // No battery driver is integrated here.
  s.batterySource = BatterySource::Unknown;
  s.batteryPctValid = false;
  s.batteryMvValid = false;

  return s;
}

}  // namespace healthreport
