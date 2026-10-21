#include "tracker.h"

#include "health_snapshot.h"

#include <cstdio>
#include <string>

#include "https_test.h"
#include "position_report.h"
#include "tls_context.h"

// ---------------------------------------------------------------------------
// Implementation notes (see the rules in tracker.h).
//  * ONE bounded cycle per step(): handshake -> sample (GNSS fix + UTC, readiness
//    CACHED after the first verified acquisition) -> movement decision -> turn
//    detection -> RECORD SELECTION -> drain ONE queued record when the send gate
//    is open.
//  * SAMPLING is DECOUPLED from the 60 s SEND gate: the sample cadence and the
//    movement decision never wait for the send interval, and the send interval
//    never forces a new GNSS acquisition. (The achieved intervals are MEASURED
//    and reported; they are never declared as reached.)
//  * A MEASUREMENT IS NOT A RECORD. Every sample feeds the movement decision, but
//    a ROUTE RECORD is only SELECTED when it carries new information (first point,
//    a real turn, a MOVING distance step of >= recordMinDistanceM, or the steady
//    interval) AND the production budget allows it (trackpolicy::RecordBudget:
//    one credit per interval, bounded burst). A refused point is COUNTED
//    (recordsDeferred) and a non-eligible sample is COUNTED (recordsDecimated):
//    nothing is dropped silently, and in steady state production (1 per interval)
//    can never exceed the send capacity (1 per interval) -- so the queue does NOT
//    grow without bound on a healthy link.
//  * The budget interval itself is raised to the longest send MEASURED so far, so
//    a slow link lowers the record rate instead of overflowing the queue.
//  * SAMPLING PRIORITY on the single UART is at SCHEDULING level: a DUE SAMPLE is
//    always taken before the send in the same cycle, and the send wait keeps the
//    DOCUMENTED URC timeout (shortening it would leave stale input on the line
//    and desynchronise the channel -- a worse failure than the gap). A long send
//    therefore still pauses sampling; that residual gap is MEASURED
//    (sampleGapMs/maxSampleGapMs), reported, and NEVER called gap-free.
//  * A failed send NEVER deletes a recorded point: the head is PEEKED, never
//    popped, until the ingest request is answered with HTTP 200. ONLY 200 counts
//    (a 4xx/5xx answer KEEPS the record queued for a bounded retry), and even a
//    200 is TRANSPORT acceptance ONLY -- a row in the Traccar database/map is
//    SEPARATE evidence and is never inferred from the status code. Records are
//    FIFO so a route is sent in order. The queue is RAM only and is LOST on a
//    power cut -- reported.
//  * Every sub-operation is bounded (AtClient / the reused modules). On a desync
//    the reused modules latch the channel and send NOTHING further, so step()
//    finishes at once and run() stops cleanly.
//  * SINGLE UART OWNER: no AT command is ever in flight at the same time as
//    another. In particular a GNSS query is NEVER issued while waiting for the
//    +HTTPACTION URC -- that overlap is not documented and is NOT assumed.
// ---------------------------------------------------------------------------

namespace tracker {

namespace {

// The ONLY ingest status accepted as "the server took this position". Anything
// else (4xx/5xx, 0 = no status, an unparsed answer) KEEPS the record queued.
constexpr int kAcceptedHttpStatus = 200;

void reportStage(StageFn fn, void* ctx, const char* name) {
  if (fn != nullptr) {
    fn(ctx, name);
  }
}

// A SHORT, fixed token for a quality-REJECTION reason code (the numeric code
// carried on flash is authoritative; this is only for the human dump).
const char* qualityReasonToken(uint8_t code) {
  switch (code) {
    case 1: return "not3d";
    case 2: return "fewsats";
    case 3: return "dop-missing";
    case 4: return "hdop";
    case 5: return "pdop";
    case 6: return "no-line";
    case 7: return "parse-failed";
    default: return "rejected";
  }
}

// PERSISTENT EVENT LOG helper (see event_log.h). A no-op when no log is attached,
// so behaviour is unchanged for every host test that does not wire one in. The
// detail is coordinate-free; it is truncated to kMaxDetail by the log itself too.
//
// UTC SEMANTICS (see event_log.h): the EVENT utc is the time the event is
// attributed to. It is NEVER a bare "sticky" value -- a last-known UTC must set
// eventlog::kUtcLastKnown and carry its age, and a value DERIVED from the
// monotonic clock through a trusted anchor must set eventlog::kUtcProjected. The
// MEASUREMENT utc (the fix's OWN time) travels in a SEPARATE field.
void emitEvent(const Config& cfg, eventlog::Kind kind, uint32_t uptimeMs,
               uint32_t utcEpoch, bool coalescable, double metric,
               const std::string& detail, uint32_t measUtcEpoch = 0,
               uint8_t utcFlags = 0, uint32_t utcAgeMs = 0,
               uint8_t stateKey = 0,
               const gnsstime::MeasDiag* diag = nullptr) {
  if (cfg.eventLog == nullptr) {
    return;
  }
  eventlog::Event e;
  e.kind = kind;
  e.uptimeMs = uptimeMs;
  e.utcEpoch = utcEpoch;
  e.coalescable = coalescable;
  e.metric = metric;
  e.measUtcEpoch = measUtcEpoch;
  e.utcFlags = utcFlags;
  e.utcAgeMs = utcAgeMs;
  // A REPETITIVE state id: no-fix/acquiring share key 1 (they alternate every
  // cycle but are ONE state), a rejection is key 2. 0 = not a repetitive state.
  e.stateKey = stateKey;
  // Carry the LAST parsed measurement's diagnostics (each with its OWN validity).
  if (diag != nullptr) {
    e.diagParseStatus = diag->parseStatus;
    e.diagReason = diag->reason;
    e.diagDopStatus = diag->dopStatus;  // per-field DOP status (0 = unknown)
    if (diag->fixModeValid) {
      e.diagFlags |= eventlog::kDiagFixMode;
      e.diagFixMode = diag->fixMode;
    }
    if (diag->satsValid) {
      e.diagFlags |= eventlog::kDiagSats;
      e.diagSats = diag->sats;
    }
    if (diag->hdopValid) {
      e.diagFlags |= eventlog::kDiagHdop;
      e.diagHdop = diag->hdop;
    }
    if (diag->pdopValid) {
      e.diagFlags |= eventlog::kDiagPdop;
      e.diagPdop = diag->pdop;
    }
    if (diag->measTimeValid) {
      e.diagFlags |= eventlog::kDiagMeasTime;
      e.measUtcEpoch = diag->measEpoch;
    }
  }
  std::snprintf(e.detail, sizeof(e.detail), "%s", detail.c_str());
  cfg.eventLog->append(e);
}

// Bounded AT handshake (fixed commands only). On success ATE0 is sent. A timeout
// latches the AtClient desync state; rather than stop on a single timed-out "AT"
// (a transient condition), ONE bounded, safe resync is attempted and the fixed
// handshake is retried. If the link is not re-verified nothing further is sent.
bool handshake(AtClient& at, const Config& cfg, StageFn onStage, void* ctx) {
  reportStage(onStage, ctx, "AT handshake");
  for (uint8_t pass = 0; pass < 2; ++pass) {
    bool gotOk = false;
    std::string response;
    for (uint8_t attempt = 0; attempt < cfg.handshakeTries; ++attempt) {
      if (at.send("AT", response, cfg.handshakeTimeoutMs, 0)) {
        gotOk = true;
        break;
      }
      if (at.desynchronized()) {
        break;
      }
    }
    if (gotOk) {
      std::string echo;
      (void)at.send("ATE0", echo, cfg.handshakeTimeoutMs, 1);
      return true;
    }
    if (!at.desynchronized()) {
      return false;  // not a lost-sync condition; retrying here cannot help
    }
    // A single timed-out "AT" latched the channel: make one BOUNDED, safe
    // recovery attempt before giving up.
    if (pass == 0 &&
        at.tryResync(cfg.gnssResyncTimeoutMs, cfg.gnssResyncTries)) {
      continue;  // re-verified: retry the fixed handshake
    }
    return false;
  }
  return false;
}

}  // namespace

const char* stepText(Step s) {
  switch (s) {
    case Step::Sent:
      return "SENT";
    case Step::NotDue:
      return "NOT_DUE";
    case Step::FixUnavailable:
      return "FIX_UNAVAILABLE";
    case Step::FixSearch:
      return "FIX_SEARCH";
    case Step::BackoffWait:
      return "BACKOFF";
    case Step::NotReady:
      return "NOT_READY";
    case Step::Desynced:
      return "DESYNCED";
    case Step::DesyncCooldown:
      return "DESYNC_COOLDOWN";
    case Step::AuthBlocked:
      return "AUTH_BLOCKED";
  }
  return "UNKNOWN";
}

// ---------------------------------------------------------------------------
// HEALTH REPORT tick (P3) -- DEFAULT OFF (the caller checks the master switch).
//
// It only decides/sends; it never touches the position queue, the position
// counters, the quality/TLS policy or the auth barrier. A REAL transmission is
// the only thing counted as an attempt; a wait/blocked decision changes nothing
// but the health state string.
// ---------------------------------------------------------------------------
enum class HealthTickOutcome { NoAction, Desynced };

HealthTickOutcome healthTick(AtClient& at, at::NowFn now, const Config& cfg,
                             Status& st, bool positionBusy, StageFn onStage,
                             void* ctx) {
  // MEANINGFUL state change only (real values, never a fabricated one).
  const std::string sig =
      st.healthClass + "|" + st.lastErrorClass + "|" +
      (st.lastQualityValid ? std::to_string(st.lastQualityClass)
                           : std::string("q?")) + "|" +
      std::to_string(st.netReady ? 1 : 0) + "|" +
      std::to_string(st.contextVerified ? 1 : 0);
  if (sig != st.healthChangeKey) {
    st.healthChangeKey = sig;
    st.healthLastChangeMs = now();
    st.healthHasChange = true;  // time 0 is a valid event time
  }

  // Bounded retry gate for a BLOCKED/unprepared path: no request was attempted,
  // so the attempt-based backoff must not be charged -- but the caller must not
  // spin either. Wrap-safe comparison.
  constexpr uint32_t kHealthBlockedRetryMs = 60000;
  if (st.healthBlockedUntilMs != 0 &&
      static_cast<int32_t>(now() - st.healthBlockedUntilMs) < 0) {
    return HealthTickOutcome::NoAction;
  }

  healthschedule::Input in;
  in.nowMs = now();
  in.lastAttemptMs = st.hasHealthReportAttempt ? st.lastHealthReportAttemptMs : 0;
  in.lastSuccessMs = st.hasHealthReportSuccess ? st.lastHealthReportSuccessMs : 0;
  in.lastChangeMs = st.healthLastChangeMs;
  in.deferSinceMs = st.healthDeferSinceMs;
  in.hasAttempt = st.hasHealthReportAttempt;
  in.hasSuccess = st.hasHealthReportSuccess;
  in.hasChange = st.healthHasChange;
  in.hasDefer = st.healthHasDefer;
  in.utcReady = st.haveReference;
  in.tlsReady = st.contextVerified;
  in.positionBusy = positionBusy;
  in.consecutiveFailures = st.healthReportConsecutiveFailures;
  const healthschedule::Decision d = healthschedule::decide(in);
  st.healthDeferSinceMs = d.nextDeferSinceMs;
  st.healthHasDefer = d.nextDeferValid;

  if (d.action == healthschedule::Action::Wait) {
    if (d.reason == healthschedule::WaitReason::WaitUtc) {
      st.healthReportState = "wait_utc";
    } else if (d.reason == healthschedule::WaitReason::WaitTls) {
      st.healthReportState = "wait_tls";
    }
    return HealthTickOutcome::NoAction;  // no AT byte, no counter change
  }

  healthreport::SourceIdentity src;
  src.id = cfg.uniqueId;
  src.firmware = cfg.healthFirmware;
  const healthreport::Snapshot snap =
      healthreport::snapshotFromTracker(st, src, now());

  healthsend::Plan hp = cfg.healthPlan;
  hp.enabled = true;  // the MASTER switch was checked by the caller
  hp.sslCfgId = cfg.sslCfgId;
  hp.commandTimeoutMs = cfg.commandTimeoutMs;
  hp.urcTimeoutMs = cfg.urcTimeoutMs;
  hp.retries = cfg.retries;

  healthsend::Result hr;
  healthsend::sendWithTransport(at, hp, snap, hr, cfg.healthTransport,
                                cfg.healthTransportCtx, onStage, ctx);

  st.lastHealthReportHttpStatus = hr.parsed ? hr.status : -1;

  // ONLY a transmitted HTTPACTION is an attempt. Preparation (HTTPINIT/URL) and
  // a blocked/unconfigured path are NOT attempts and must not move lastAttempt.
  if (hr.actionAttempted) {
    ++st.healthReportAttempts;
    st.hasHealthReportAttempt = true;
    st.lastHealthReportAttemptMs = now();
  }

  if (hr.desynced || at.desynchronized()) {
    st.desynced = true;
    st.lastReason = "AT channel desynchronised during the health report";
    return HealthTickOutcome::Desynced;
  }

  switch (hr.outcome) {
    case healthsend::Outcome::Sent:
      if (hr.accepted) {  // ONLY the defined accepted response (HTTP 2xx)
        ++st.healthReportSuccesses;
        st.hasHealthReportSuccess = true;
        st.lastHealthReportSuccessMs = now();
        st.healthReportConsecutiveFailures = 0;
        st.healthBlockedUntilMs = 0;
        st.healthReportState = "ok";
        st.lastReason = "health report accepted (HTTP 2xx)";
      } else {
        ++st.healthReportFailures;
        if (st.healthReportConsecutiveFailures < 255) {
          ++st.healthReportConsecutiveFailures;
        }
        st.healthReportState = (hr.status == 0) ? "network" : "http";
        st.lastReason =
            "health report was NOT accepted (HTTP status was not 2xx)";
      }
      break;
    case healthsend::Outcome::Failed:
      if (hr.actionAttempted) {
        // The request really went out and failed: charge the failure backoff.
        ++st.healthReportFailures;
        if (st.healthReportConsecutiveFailures < 255) {
          ++st.healthReportConsecutiveFailures;
        }
        st.healthReportState = "http";
        st.lastReason = "health report did not return a usable HTTP result";
      } else {
        // PREPARATION failure: visible, but NOT an attempt and NOT a request
        // failure. A bounded retry gate prevents a fast retry loop.
        st.healthReportState = "preparation_failed";
        if (st.lastReason.empty()) {
          st.lastReason = "health request could not be prepared";
        }
        st.healthBlockedUntilMs = now() + kHealthBlockedRetryMs;
      }
      break;
    case healthsend::Outcome::Blocked:
      st.healthReportState = "blocked";
      if (st.lastReason.empty()) {
        st.lastReason = hr.reason;
      }
      st.healthBlockedUntilMs = now() + kHealthBlockedRetryMs;
      break;
    case healthsend::Outcome::NotConfigured:
      st.healthReportState = "not_configured";
      st.healthBlockedUntilMs = now() + kHealthBlockedRetryMs;
      break;
    case healthsend::Outcome::InvalidTarget:
      st.healthReportState = "invalid_target";
      st.healthBlockedUntilMs = now() + kHealthBlockedRetryMs;
      break;
    case healthsend::Outcome::Disabled:
      st.healthReportState = "disabled";
      break;
    case healthsend::Outcome::Desynced:
      break;  // handled above
  }
  return HealthTickOutcome::NoAction;
}

Step step(AtClient& at, at::NowFn now, at::DelayFn delay, const Config& cfg,
          Status& st, StageFn onStage, void* ctx) {
  (void)delay;
  // OPTIONAL non-blocking tick (console log-read). It runs BEFORE any AT traffic
  // and must never block on the modem. No-op when not wired.
  if (cfg.onTick != nullptr) {
    cfg.onTick(cfg.onTickCtx);
  }
  st.active = true;

  // GATE ORDER (fixed, asserted by the tests):
  //   onTick -> AuthBlocked -> DESYNC COOLDOWN -> DESYNC/recovery -> normal work.

  // An experimental USERDATA header may still be installed in the modem. This
  // is a process-wide TERMINAL blocker, independent of whether a record is
  // currently queued. It is checked BEFORE the cooldown gate, so a cooldown can
  // never DEFER (or hide) it: stop before the startup root check (or any other AT
  // traffic) and do not mark that check as completed.
  if (httpstest::authorizationBarrierActive()) {
    st.authBarrierTripped = true;
    st.lastHttpStatus = -1;
    st.lastErrorClass = "AUTH_BARRIER";
    st.lastReason =
        "experimental authorized HTTP header left an UNVERIFIED modem USERDATA "
        "state (cleanup undocumented, AT+HTTPTERM unverified); tracking STOPPED";
    reportStage(onStage, ctx, st.lastReason.c_str());
    emitEvent(cfg, eventlog::Kind::Recovery, now(), 0, /*coalescable=*/true,
              -1.0, "auth_barrier");
    return Step::AuthBlocked;
  }

  // --- 0a) DESYNC COOLDOWN: the UART is left COMPLETELY ALONE -----------------
  // The bounded burst is spent, so NOTHING is written until the fixed window
  // expires -- not even the fixed "AT" probe -- and no health/position request is
  // prepared (an unverified channel must never carry an HTTP attempt). The console
  // tick above already ran, so the log console stays alive while cooling. Elapsed
  // time uses UNSIGNED arithmetic (wrap-safe); the FLAG, never a 0 sentinel, says
  // whether a countdown is armed, so a clock reading 0 is harmless.
  if (st.desyncCooldownActive) {
    const uint32_t cooledMs = now() - st.desyncCooldownStartMs;
    if (cooledMs < cfg.desyncCooldownMs) {
      st.lastErrorClass = "AT_DESYNC";
      return Step::DesyncCooldown;
    }
    // Window elapsed: reopen a FRESH bounded burst. The budget is renewed by TIME
    // only -- an individual success never refills it. Control then FALLS THROUGH to
    // the desync gate below, so the bounded tryResync/verification runs BEFORE any
    // GNSS/net/TLS/health work; if it fails, normal tracking is NOT entered.
    st.desyncCooldownActive = false;
    st.desyncRecoveryExhausted = false;
    st.desyncRecoveries = 0;
    st.lastReason = "desync cooldown elapsed; retrying the bounded AT recovery";
    reportStage(onStage, ctx, st.lastReason.c_str());
    emitEvent(cfg, eventlog::Kind::Recovery, now(), 0, /*coalescable=*/true, -1.0,
              "desync_cooldown_elapsed");
  }

  // --- 0) Desync guard: nothing may be sent on a lost channel --------------
  // While the latch holds, ONLY the bounded drain + verified handshake runs (in
  // run()); no GNSS/net/TLS/health command can be reached from here.
  if (at.desynchronized()) {
    st.desynced = true;
    st.lastReason = "AT channel desynchronised; no further commands are sent";
    emitEvent(cfg, eventlog::Kind::Desync, now(), 0, /*coalescable=*/true, -1.0,
              "AT channel desynchronised");
    return Step::Desynced;
  }

  // --- 1) Bounded AT handshake (once) --------------------------------------
  if (!st.handshakeOk) {
    if (!handshake(at, cfg, onStage, ctx)) {
      if (at.desynchronized()) {
        st.desynced = true;
        st.lastReason = "AT channel desynchronised during the handshake";
        return Step::Desynced;
      }
      st.lastReason = "no AT reply from the modem";
      return Step::NotReady;
    }
    st.handshakeOk = true;
  }

  // --- 2) Scheduling: SAMPLING is DECOUPLED from the SEND gate -------------
  // The sample cadence and the movement decision run on their OWN clock; the
  // send gate only decides when a QUEUED record is transmitted. A sample is also
  // ALWAYS taken while the first anchor is still being assembled.
  const uint32_t nowMs = now();

  // --- HEALTH REPORT (P3, DEFAULT OFF) -------------------------------------
  // Byte-identical when disabled. `positionBusy` is conservative: ANY queued
  // record (or a due send) keeps the position path first; the scheduler may
  // override after its bounded (2 min) deferral.
  if (cfg.healthReportEnabled) {
    const bool positionBusy = (st.queue.count > 0);
    if (healthTick(at, now, cfg, st, positionBusy, onStage, ctx) ==
        HealthTickOutcome::Desynced) {
      st.lastErrorClass = "AT_DESYNC";
      emitEvent(cfg, eventlog::Kind::Desync, now(), 0, /*coalescable=*/true,
                -1.0, "health report desync");
      return Step::Desynced;
    }
  }

  // --- HEALTH: a position-RECORD-INDEPENDENT status line (never a fake position).
  // It states WHICH layer blocks (GNSS no-fix / quality / anchor / network / TLS /
  // HTTP / desync) and is emitted at most once per cfg.healthIntervalMs so a long
  // outage is visible without flooding. It NEVER creates a record or a send.
  const auto noteHealth = [&](const char* cls, const std::string& reason) {
    st.healthClass = cls;
    st.healthReason = reason;
    st.lastHealthOk = (std::string(cls) == "OK");
    const uint32_t hn = now();
    if (st.healthEmits == 0 ||
        trackpolicy::elapsedMs(hn, st.lastHealthMs) >= cfg.healthIntervalMs) {
      st.lastHealthMs = hn;
      ++st.healthEmits;
      const std::string line = std::string("health: ") + cls + " - " + reason;
      reportStage(onStage, ctx, line.c_str());
    }
  };
  const bool anchorReady = st.anchor.hasAnchor && st.movement.hasAnchor;
  const uint32_t sampleIntervalMs =
      st.movement.moving ? cfg.movingSampleIntervalMs : cfg.sampleIntervalMs;
  const bool sampleDue =
      !st.hasSampled || sampleIntervalMs == 0 ||
      trackpolicy::elapsedMs(nowMs, st.lastSampleMs) >= sampleIntervalMs;
  // SEND cadence, SPLIT BY MODE, with a BACKLOG override: while a backlog is
  // waiting, the gate uses the SHORT backlog interval, so a fast (or recovered)
  // link is never throttled by the slow PARK cadence. The UART still carries ONE
  // exchange at a time and a due sample is still taken BEFORE the send.
  // A pending MOVE-CANDIDATE counts as moving for the cadence: the route must not
  // lose its beginning to the park cadence while movement is still unconfirmed.
  const bool movingNow = st.movement.moving || st.movementPending;
  const bool backlogWaiting = st.queue.count >= cfg.backlogSendThreshold;
  const uint32_t sendIntervalSec =
      backlogWaiting ? cfg.cadence.backlogSendIntervalSec
                     : (movingNow ? cfg.cadence.movingSendIntervalSec
                                  : cfg.cadence.sendIntervalSec);
  st.lastEffectiveSendIntervalSec = sendIntervalSec;
  const bool sendDue = trackpolicy::sendAllowed(
      nowMs, st.lastSendMs, st.hasSent, sendIntervalSec);
  // A sample is ALWAYS taken while the first anchor is being assembled, on its
  // own cadence, AND when a send is due but the queue is empty (there must be
  // something to send). Sampling therefore never waits for the send gate.
  const bool needSample =
      !anchorReady || sampleDue || (sendDue && st.queue.count == 0);

  if (!needSample && !(sendDue && st.queue.count > 0)) {
    st.lastReason = "not due: sample/send interval not reached";
    ++st.skipCount;
    noteHealth("IDLE", "sample/send interval not reached");
    return Step::NotDue;
  }

  bool sampledFix = false;

  // --- 3) Acquire a fresh fix + UTC (bounded SLICES; GNSS left ON) ----------
  // SCHEDULER-LEVEL SLICING (fix for the proven starvation defect): the bounded
  // acquisition attempt (cfg.gnssMaxWaitMs, the documented <= 10 min cap) is
  // executed as a series of SHORT slices. Each step() spends at most
  // cfg.gnssSliceMs inside the GNSS search and then RETURNS, so the send gate is
  // re-evaluated between two slices and a due queue record can never be blocked
  // for the whole attempt window. The attempt accounting lives in Status, so the
  // TOTAL search stays bounded by the documented cap (the next cycle starts a
  // FRESH attempt once it is spent) and the GNSS engine is still left ON.
  if (needSample) {
    if (!st.gnssAttemptActive ||
        trackpolicy::elapsedMs(nowMs, st.gnssAttemptStartMs) >=
            cfg.gnssMaxWaitMs) {
      st.gnssAttemptActive = true;
      st.gnssAttemptStartMs = nowMs;
      ++st.gnssAttempts;
    }
    const uint32_t attemptUsedMs =
        trackpolicy::elapsedMs(nowMs, st.gnssAttemptStartMs);
    const uint32_t attemptLeftMs = cfg.gnssMaxWaitMs - attemptUsedMs;
    uint32_t sliceMs = cfg.gnssSliceMs;
    if (sliceMs > attemptLeftMs) {
      sliceMs = attemptLeftMs;
    }
    // This slice ends the attempt when it consumes the remaining budget.
    const bool sliceEndsAttempt = (sliceMs >= attemptLeftMs);
    st.gnssSlices++;

    reportStage(onStage, ctx, "acquire GNSS fix + UTC (bounded slice)");
    gnsstime::Plan gp;
    gp.maxWaitMs = sliceMs;  // <= ONE short slice, never the whole attempt
    // ONE status line per slice, emitted INSIDE the slice. Previously
    // statusIntervalMs == sliceMs swallowed the "AT+CGPSINFO wait" line (the
    // status deadline landed exactly at the slice end): use ~half the slice,
    // floored at 5 s and never longer than the slice itself.
    {
      const uint32_t halfSlice = sliceMs / 2u;
      gp.statusIntervalMs = (halfSlice > 5000u) ? halfSlice : 5000u;
      if (sliceMs > 0u && gp.statusIntervalMs > sliceMs) {
        gp.statusIntervalMs = sliceMs;
      }
    }
    gp.pollIntervalMs = cfg.gnssPollIntervalMs;
    gp.readyWaitMs = cfg.gnssReadyWaitMs;
    gp.probeTimeoutMs = cfg.gnssProbeTimeoutMs;
    gp.maxProbeRounds = cfg.gnssMaxProbeRounds;
    // The controlled recovery power-cycle is allowed at most ONCE per tracker
    // lifetime: the budget lives in Status (it survives across step() calls).
    gp.allowRecovery = cfg.gnssAllowRecovery && st.gnssRecoveryAvailable;
    gp.commandTimeoutMs = cfg.commandTimeoutMs;
    gp.powerTimeoutMs = cfg.powerTimeoutMs;
    gp.retries = cfg.retries;
    gp.maxResyncs = cfg.gnssMaxResyncs;
    gp.resyncTimeoutMs = cfg.gnssResyncTimeoutMs;
    gp.resyncTries = cfg.gnssResyncTries;
    gp.captureFix = true;  // this module needs the position
    // ONE verified sample per bounded call; the "5 DISTINCT GNSS times" rule is
    // enforced ACROSS calls by the persistent estimator.
    gp.qualitySampleGoal = 1;
    gp.maxQualitySamples = trackpolicy::kMaxAnchorSamples;
    // EXPERIMENTAL quality policy (default strict): only consulted when enabled.
    gp.qualityAllowFair = cfg.allowFairQuality;
    gp.qualityFairMaxHdop = cfg.fairQualityMaxHdop;
    gp.qualityFairMaxPdop = cfg.fairQualityMaxPdop;
    // OPT-IN no-fix cross-check (diagnostic only): see tracker.h.
    gp.noFixCgnssProbe = cfg.gnssNoFixCgnssProbe;
    gp.noFixCgnssProbeIntervalMs = cfg.gnssNoFixCgnssProbeIntervalMs;
    gp.maxNoFixCgnssProbes = cfg.gnssNoFixCgnssProbeMax;
    // READINESS CACHE: the full (bounded but long) readiness flow runs only on a
    // cold boot or after a terminal ERROR / power loss / restart, which clears
    // this flag again (see the Result::readinessInvalid handling below).
    gp.readinessVerified = st.gnssReadyCached;

    const uint32_t gnssAcquireStartMs = now();
    gnsstime::Result gr;
    gnsstime::run(at, now, delay, gp, gr, onStage, ctx);
    const uint32_t gnssAcquireMs =
        trackpolicy::elapsedMs(now(), gnssAcquireStartMs);

    // Surface the (coordinate-free) acquisition diagnostics on every cycle.
    st.gnssPolls = gr.polls;
    st.gnssNoFix = gr.wellFormedNoFix;
    st.gnssMalformed = gr.malformedFixes;
    st.gnssMissing = gr.missingLines;
    st.gnssTimeouts = gr.pollTimeouts;
    st.gnssErrors = gr.pollErrors;
    st.gnssOverflows = gr.pollOverflows;
    st.gnssBusy = gr.pollBusy;
    st.gnssInvalidUtc = gr.invalidUtcFixes;
    st.gnssResyncs = gr.resyncs;
    st.gnssLastPollMs = gr.lastPollMs;
    st.gnssLastOutcome = gr.lastPollOutcome;
    st.gnssReadiness = gr.readinessText;
    // The readiness flow was SKIPPED because this boot had already verified the
    // engine, but the poll then hit a terminal ERROR: report honestly that the
    // cached readiness is no longer valid (and it will be re-verified next time).
    if (gp.readinessVerified && gr.readinessInvalid) {
      st.gnssReadiness =
          "NOT ready (cached readiness invalidated by a terminal ERROR)";
    }
    st.gnssInitialPowerState = gr.initialPowerState;
    st.gnssPowerOnSent = gr.powerOnSent;
    st.gnssPowerOnOutcome = gr.powerOnOutcome;
    st.gnssReadyUrc = gr.readyUrcSeen;
    st.gnssProbeAnswered = gr.probeAnswered;
    st.gnssProbeCgps = gr.probeCgpsOutcome;
    st.gnssProbeCgnss = gr.probeCgnssOutcome;
    st.gnssErrorStorm = gr.errorStorm;
    if (gr.recoveryUsed) {
      st.gnssRecoveryAvailable = false;
      st.gnssRecoveryUsed = true;
    }

    // Readiness-cache lifecycle: a verified flow CACHES readiness; a terminal
    // ERROR / storm INVALIDATES it so the full flow runs again next time.
    if (gr.engineReady) {
      st.gnssReadyCached = true;
    }
    if (gr.readinessInvalid) {
      st.gnssReadyCached = false;
    }

    st.anchorSamplesAccepted += gr.sampleCount;
    st.anchorDuplicates += gr.duplicateTimeSkipped;
    st.anchorUnmatched += gr.unmatchedRejected;
    // QUALITY counters: make the ACTIVE policy's effect observable on a RUNNING
    // device (accumulated across cycles, coordinate-free).
    st.goodSamples += gr.goodAcceptedCount;
    st.fairSamples += gr.fairAcceptedCount;
    st.rejectedSamples += gr.qualityRejected;

    // Keep the LAST PARSED measurement's quality/validity SEPARATE from the
    // accepted-fix time. A rejected/unmatched measurement updates these fields
    // (so the health snapshot can explain the blocker) but never `lastFixEpoch`.
    if (gr.lastMeas.attempted || gr.qualityAcceptedCount > 0u ||
        gr.qualityRejected > 0u) {
      st.lastFixModeValid = gr.lastMeas.fixModeValid;
      st.lastFixMode = gr.lastFixMode;
      st.lastSatsValid = gr.lastMeas.satsValid;
      st.lastSats = gr.lastSats;
      st.lastHdopValid = gr.lastMeas.hdopValid;
      st.lastHdop = gr.lastHdop;
      st.lastPdopValid = gr.lastMeas.pdopValid;
      st.lastPdop = gr.lastPdop;
      if (gr.qualityAcceptedCount > 0u) {
        st.lastQualityValid = true;
        st.lastQualityClass = (gr.goodAcceptedCount > 0u) ? 0 : 1;
      } else if (gr.qualityRejected > 0u) {
        st.lastQualityValid = true;
        st.lastQualityClass = 2;
      } else {
        // Parsed but neither accepted nor quality-rejected (unmatched/duplicate):
        // the fields stay valid, the quality LABEL does not.
        st.lastQualityValid = false;
        st.lastQualityClass = -1;
      }
    }

    // --- PERSISTENT EVENT LOG: GNSS / QUALITY state --------------------------
    // A NO-FIX or a REJECTED state is re-emitted EVERY cycle so the log COALESCES
    // the repeats into ONE summary (first/last time, repeat count, min/max HDOP);
    // an ACCEPTED (GOOD/FAIR) measurement is emitted ONLY on a class TRANSITION.
    // Nothing here is a position: fix mode, the satellite COUNT and DOP values
    // only -- and the satellite count is the REPORTED count, never "used" as an
    // accuracy claim.
    {
      const bool haveFix = (gr.lastFixMode >= 2);
      int state = -2;  // -2 none, -1 no-fix, 0 Good, 1 Fair, 2 Rejected
      std::string detail;
      double metric = -1.0;
      if (gr.qualityAcceptedCount > 0) {
        state = (gr.goodAcceptedCount > 0) ? 0 : 1;
        detail = (state == 0) ? "GOOD" : "FAIR";
        char b[48];
        std::snprintf(b, sizeof(b), " fix=%d sats=%d hdop=%.1f pdop=%.1f",
                      gr.lastFixMode, gr.lastSats, gr.lastHdop, gr.lastPdop);
        detail += b;
      } else if (gr.qualityRejected > 0) {
        state = 2;
        detail = "REJECTED";
        metric = gr.lastHdop;  // the gate's HDOP, for the summary min/max
      } else if (!haveFix) {
        state = -1;
        detail = "no-fix";
      }
      if (state == -1 || state == 2) {
        const bool rejected = (state == 2);
        // THREE SEPARATE time concepts:
        //   * accepted-fix time  = gr.epochUtc (only when a fix was ACCEPTED);
        //   * rejected-answer measurement time = gr.lastMeas (kept ONLY when THAT
        //     answer validated its own UTC -- NEVER inferred from gr.epochUtc);
        //   * event time         = the time this entry is attributed to.
        // A rejection does NOT fabricate an event time (stays UNKNOWN, 0); the
        // measurement time travels SEPARATELY as `mu`. "gr.epochUtc == 0" is NEVER
        // read as "the module answer had no UTC".
        uint32_t meas = 0u;
        uint8_t flags = 0u;
        uint32_t age = 0u;
        if (rejected) {
          detail = qualityReasonToken(gr.lastMeas.reason);
        } else if (gr.epochUtc != 0u) {
          // no-fix: the event UTC is a LAST-KNOWN value; its age is recorded.
          flags |= eventlog::kUtcLastKnown;
          age = st.haveReference ? trackpolicy::elapsedMs(now(), st.refMs) : 0u;
        }
        emitEvent(cfg, rejected ? eventlog::Kind::Quality
                                : eventlog::Kind::GnssNoFix,
                  now(), rejected ? 0u : gr.epochUtc, /*coalescable=*/true, metric,
                  detail, meas, flags, age, rejected ? uint8_t{2} : uint8_t{1},
                  rejected ? &gr.lastMeas : nullptr);
        st.lastEventFixState = state;
      } else if (state >= 0 && state != st.lastEventFixState) {
        st.lastEventFixState = state;
        emitEvent(cfg, eventlog::Kind::GnssFix, now(), gr.epochUtc, false, -1.0,
                  detail, gr.epochUtc);
      }
      // The bounded acquisition itself is a STAGE: its MEASURED duration is kept
      // as a coalesced summary (min/max ms), so a long wait is explainable later.
      emitEvent(cfg, eventlog::Kind::Stage, now(), 0, /*coalescable=*/true,
                static_cast<double>(gnssAcquireMs), "gnss_acquire", 0, 0, 0, 1);
    }

    // MEASURED sampling cadence (coordinate-free): the real gap between samples.
    if (st.hasSampled) {
      const uint32_t gap = trackpolicy::elapsedMs(now(), st.lastSampleMs);
      st.sampleGapMs = gap;
      if (gap > st.maxSampleGapMs) {
        st.maxSampleGapMs = gap;
      }
    }
    st.hasSampled = true;
    st.lastSampleMs = now();

    // PERIODIC STATUS: ONE compact, coordinate-free status stage every
    // cfg.statusIntervalMs. The FIRST cycle emits immediately (lastStatusMs == 0) so
    // a cold start is visible at once; the caller prints policy/counters/stack.
    {
      const uint32_t sn = now();
      if (st.lastStatusMs == 0 ||
          trackpolicy::elapsedMs(sn, st.lastStatusMs) >= cfg.statusIntervalMs) {
        st.lastStatusMs = sn;
        reportStage(onStage, ctx, "periodic status");
      }
      // SPARSE PERSISTENT SUMMARY (coordinate-free): MUCH rarer than the console
      // status line, so the fixed 40-record ring covers HOURS at the current
      // event frequency instead of minutes. Counters only, never a position.
      if (st.lastLogSummaryMs == 0 ||
          trackpolicy::elapsedMs(sn, st.lastLogSummaryMs) >=
              cfg.eventLogSummaryIntervalMs) {
        st.lastLogSummaryMs = sn;
        // The sparse summary ALSO carries the LOG's OWN health, so a later reader can
        // tell a quiet session from one whose records were DROPPED (ring full) or
        // whose writes FAILED -- WITHOUT a new record type and WITHOUT an extra
        // write: these fields ride on the EXISTING sparse cadence.
        const uint32_t ldr =
            (cfg.eventLog != nullptr) ? cfg.eventLog->stats().dropped : 0u;
        const uint32_t lwe =
            (cfg.eventLog != nullptr) ? cfg.eventLog->stats().writeErrors : 0u;
        const uint32_t lpa =
            (cfg.eventLog != nullptr) ? cfg.eventLog->oldestPendingAgeMs() : 0u;
        char sum[112];
        std::snprintf(sum, sizeof(sum),
                      "good=%lu fair=%lu rej=%lu q=%u sent=%lu dr=%lu we=%lu pa=%lu",
                      static_cast<unsigned long>(st.goodSamples),
                      static_cast<unsigned long>(st.fairSamples),
                      static_cast<unsigned long>(st.rejectedSamples),
                      static_cast<unsigned>(st.queue.count),
                      static_cast<unsigned long>(st.successCount),
                      static_cast<unsigned long>(ldr),
                      static_cast<unsigned long>(lwe),
                      static_cast<unsigned long>(lpa));
        emitEvent(cfg, eventlog::Kind::Summary, sn, 0, false, -1.0, sum);
      }
    }

    // --- Feed the MATCHED samples into the PERSISTENT estimator IMMEDIATELY ---
    if (!st.anchor.hasAnchor && gr.sampleCount > 0) {
      double aLat = 0.0;
      double aLon = 0.0;
      trackpolicy::AnchorEstimate est;
      const uint16_t repeatsBefore = st.anchor.duplicates;
      for (uint8_t i = 0; i < gr.sampleCount; ++i) {
        // GOOD-ONLY: a FAIR measurement must NEVER build or move the sensitive park
        // anchor. It is a raw, experimental label and is kept OUT of the estimator.
        if (gr.samples[i].qualityClass != trackpolicy::QualityClass::Good) {
          continue;
        }
        trackpolicy::AnchorSample smp;
        smp.lat = gr.samples[i].latitude;
        smp.lon = gr.samples[i].longitude;
        smp.epoch = gr.samples[i].epoch;
        smp.hdop = gr.samples[i].hdop;
        est = trackpolicy::feedAnchorSample(smp, now(), cfg.anchor, st.anchor,
                                            aLat, aLon);
        if (est.outcome == trackpolicy::AnchorOutcome::Established) {
          st.movement.hasAnchor = true;
          st.movement.anchorLat = aLat;
          st.movement.anchorLon = aLon;
          break;
        }
      }

      if (st.anchor.duplicates > repeatsBefore) {
        st.anchorDuplicates +=
            static_cast<uint32_t>(st.anchor.duplicates - repeatsBefore);
      }

      st.lastAnchorKept = est.keptSamples;
      st.lastAnchorOutliers = est.outlierSamples;
      st.lastAnchorSpreadM = est.spreadM;
      st.lastAnchorHdopMin = est.hdopMin;
      st.lastAnchorHdopMean = est.hdopMean;
      st.lastAnchorHdopMax = est.hdopMax;

      char note[224];
      switch (est.outcome) {
        case trackpolicy::AnchorOutcome::Established:
          st.lastAnchorOutcome = "ESTABLISHED";
          std::snprintf(
              note, sizeof(note),
              "anchor established: HDOP-weighted mean of %u consistent quality "
              "fixes (outliers %u, spread %.1f m, hdop min/mean/max "
              "%.1f/%.1f/%.1f)",
              static_cast<unsigned>(est.keptSamples),
              static_cast<unsigned>(est.outlierSamples), est.spreadM, est.hdopMin,
              est.hdopMean, est.hdopMax);
          reportStage(onStage, ctx, note);
          break;
        case trackpolicy::AnchorOutcome::InsufficientSet:
          st.lastAnchorOutcome = "INSUFFICIENT";
          ++st.anchorDiscards;
          std::snprintf(
              note, sizeof(note),
              "anchor NOT built: only %u of %u distinct samples were consistent "
              "(outliers %u, spread %.1f m > %.1f m); window DISCARDED, a fresh "
              "one starts -- no anchor is guessed",
              static_cast<unsigned>(est.keptSamples),
              static_cast<unsigned>(est.acceptedSamples),
              static_cast<unsigned>(est.outlierSamples), est.spreadM,
              cfg.anchor.maxSpreadM);
          reportStage(onStage, ctx, note);
          break;
        case trackpolicy::AnchorOutcome::WindowExpired:
          st.lastAnchorOutcome = "EXPIRED";
          ++st.anchorDiscards;
          std::snprintf(
              note, sizeof(note),
              "anchor window EXPIRED after %lu min without a consistent set (%u "
              "distinct samples); window DISCARDED, a fresh one starts",
              static_cast<unsigned long>(cfg.anchor.windowMs / 60000u),
              static_cast<unsigned>(est.acceptedSamples));
          reportStage(onStage, ctx, note);
          break;
        case trackpolicy::AnchorOutcome::Collecting:
        default:
          st.lastAnchorOutcome = "COLLECTING";
          std::snprintf(
              note, sizeof(note),
              "anchor building: %u/%u distinct quality samples (duplicates %lu, "
              "unmatched %lu) -- no anchor yet, nothing is sent",
              static_cast<unsigned>(st.anchor.count),
              static_cast<unsigned>(cfg.anchor.sampleGoal),
              static_cast<unsigned long>(st.anchorDuplicates),
              static_cast<unsigned long>(st.anchorUnmatched));
          reportStage(onStage, ctx, note);
          break;
      }
    }

    // ANCHOR outcome TRANSITION (coordinate-free: kept/outliers/spread only).
    if (st.lastAnchorOutcome != st.lastEventAnchor) {
      st.lastEventAnchor = st.lastAnchorOutcome;
      char ab[48];
      std::snprintf(ab, sizeof(ab), "%s kept=%u spread=%.1f",
                    st.lastAnchorOutcome.empty() ? "?"
                                                 : st.lastAnchorOutcome.c_str(),
                    static_cast<unsigned>(st.lastAnchorKept),
                    st.lastAnchorSpreadM);
      emitEvent(cfg, eventlog::Kind::Anchor, now(), 0, false, -1.0, ab);
    }

    if (at.desynchronized() || gr.desynced) {
      st.desynced = true;
      st.lastReason = "AT channel desynchronised during GNSS acquisition";
      noteHealth("AT_DESYNC", st.lastReason);
      emitEvent(cfg, eventlog::Kind::Desync, now(), 0, /*coalescable=*/true, -1.0,
                "AT channel desynchronised during GNSS acquisition");
      return Step::Desynced;
    }
    if (!gr.timeFound || !gr.fix.valid) {
      if (!gr.engineReady || gr.errorStorm) {
        st.lastErrorClass = "GNSS";
        st.lastReason = gr.reason.empty()
                            ? std::string("the GNSS engine is not ready")
                            : gr.reason;
        ++st.readyFailures;
        noteHealth("RECOVERY", st.lastReason);
        return Step::NotReady;  // bounded re-prepare + backoff
      }
      st.lastErrorClass = "GNSS";
      st.lastReason =
          "no valid GNSS fix/UTC yet; the GNSS engine stays ON and the bounded "
          "search is retried";
      ++st.skipCount;
      // A QUALITY rejection is told APART from a plain no-fix: the module HAS a
      // fix but the initial quality gate refused it (e.g. HDOP/PDOP too high).
      if (gr.lastPollOutcome == "quality-rejected") {
        noteHealth("QUALITY_REJECTED", gr.lastQualityReason.empty()
                                           ? std::string("quality gate refused")
                                           : gr.lastQualityReason);
      } else {
        noteHealth("GNSS_NO_FIX", st.lastReason);
      }
      // A due QUEUED record is NOT blocked by a fix-less search: the record
      // carries its OWN measurement time (never a fabricated "fresh" fix).
      //
      // The prerequisites are enforced (and REPORTED) by the SEND section itself:
      // a trusted UTC reference is required before the TLS context is provisioned
      // or verified, and only an HTTP 200 releases a record. `contextVerified` is
      // deliberately NOT required HERE: the bounded desync recovery invalidates
      // that verdict on purpose, and a fresh fix must not be needed to re-verify
      // TLS with the trusted reference that is still held. When there is nothing
      // to send, the cycle still ends here.
      const bool sendableBacklog = (sendDue && st.queue.count > 0);
      if (!sendableBacklog) {
        if (sliceEndsAttempt) {
          // The bounded attempt is spent: end it (the NEXT cycle starts a fresh
          // one) and let run() wait the documented retry interval.
          st.gnssAttemptActive = false;
          return Step::FixUnavailable;  // NOT a permanent stop
        }
        return Step::FixSearch;  // the attempt continues: next slice shortly
      }
      // Fall through to the SEND section with NO fresh fix.
    } else {

    // The running UTC reference is refreshed from EVERY valid fix.
    st.haveReference = true;
    st.refEpoch = gr.epochUtc;
    st.refMs = now();
    st.lastFixEpoch = gr.epochUtc;
    st.lastGnssEpoch = gr.epochUtc;  // diagnostic: the last SUCCESSFUL GNSS UTC

    // --- 3b) No anchor yet: the FIRST valid quality fix is STILL recorded -----
    // A missing park anchor must NOT block ALL communication. The fix that reaches
    // this point already passed the quality gate and carries position, time,
    // quality, speed and course from ONE verified measurement, so it is stored as
    // a record and the SEND section runs. Movement filtering (park anchor /
    // relocation / turns) starts as soon as the anchor exists. The fix is NEVER
    // forced onto the anchor and the quality gate is NEVER relaxed.
    const bool haveAnchor = st.anchor.hasAnchor;
    trackpolicy::MovementResult mr;  // default (no movement info) when no anchor
    bool turnNow = false;            // set only while the park anchor exists
    if (!haveAnchor) {
      // FIRST valid quality fix: RECORD it and let the SEND section run. The park
      // anchor is an INDEPENDENT background estimate -- it must NOT block the first
      // usable position. The fix already passed the quality gate and carries
      // position, time, quality, speed and course from ONE verified measurement; it
      // is never re-stamped and no quality threshold is relaxed. Movement/park
      // filtering simply starts once the anchor is built.
      st.lastMovementDecision = "PENDING-ANCHOR";
      st.lastReason =
          "first quality fix recorded before the park anchor exists; the anchor "
          "keeps building in the background";
      noteHealth("OK", "first quality fix recorded/sent before the park anchor");
    }
    // Movement is driven by EVERY accepted measurement (GOOD or FAIR). The movement
    // REFERENCE is a SEPARATE concept from the sensitive park anchor: with no park
    // anchor it self-seeds on the first accepted fix (MovementDecision::First) and
    // then accumulates a time-ordered candidate history. A FAIR sample can therefore
    // START and CONFIRM movement on its own -- but only under the EXISTING movement
    // rules (>= 3 time-ordered samples, each step >= pairMinM, a consistent
    // derived/GNSS speed): a SINGLE FAIR sample can never start movement. The
    // sensitive park anchor is still built/moved ONLY by GOOD measurements (the
    // anchor feed above), so this does NOT let FAIR define the park point.
    if (gr.qualityAcceptedCount > 0u) {

    // --- 3c) Movement decision on EVERY accepted sample ----------------------
    trackpolicy::MovementFix mf;
    mf.lat = gr.fix.latitude;
    mf.lon = gr.fix.longitude;
    mf.speedValid = gr.fix.speedValid;
    mf.speedKmh = gr.fix.speedKmh;
    mf.epoch = gr.epochUtc;
    // COORDINATE-DERIVED speed of THIS sample pair, from their own VALID GNSS
    // times. It is the movement-speed fallback when the answer carried no usable
    // <speed> field: it is derived from the same measurement chain -- a speed from
    // a DIFFERENT command is never substituted.
    if (st.hasPrevSample && st.prevSampleEpoch != 0 &&
        gr.epochUtc > st.prevSampleEpoch) {
      const double prevStepM = trackpolicy::haversineMeters(
          st.prevSampleLat, st.prevSampleLon, gr.fix.latitude, gr.fix.longitude);
      mf.derivedSpeedKmh =
          (prevStepM / static_cast<double>(gr.epochUtc - st.prevSampleEpoch)) *
          3.6;
    }
    trackpolicy::MovementThresholds mth;
    mth.anchorRadiusM = cfg.anchorRadiusM;
    mth.gnssMoveSpeedKmh = cfg.gnssMoveSpeedKmh;
    mth.computedMoveMinKmh = cfg.computedMoveMinKmh;
    mth.pairMinM = cfg.pairMinM;
    mth.clusterMaxM = cfg.clusterMaxM;
    mth.movingExitKmh = cfg.movingExitKmh;
    mth.relocateMinM = cfg.relocateMinM;
    mth.relocateClusterM = cfg.relocateClusterM;
    mth.relocateBearingSpreadDeg = cfg.relocateBearingSpreadDeg;
    mth.relocateMinSpanSec = cfg.relocateMinSpanSec;

    mr = trackpolicy::evaluateMovement(mf, mth, st.movement);
    st.lastMovementDecision = trackpolicy::movementDecisionText(mr.decision);
    st.lastMovementDistanceM = mr.distanceFromAnchorM;
    st.lastMovementStepM = mr.stepDistanceM;
    st.lastMovementGnssKmh = mr.gnssSpeedKmh;
    st.lastMovementComputedKmh = mr.computedSpeedKmh;

    // MOVEMENT decision TRANSITION (coordinate-free: distances in m, speeds in
    // km/h only). Emitted once per DECISION change, never per sample.
    if (st.lastMovementDecision != st.lastEventMovement) {
      st.lastEventMovement = st.lastMovementDecision;
      char md[48];
      std::snprintf(md, sizeof(md), "%s d=%.1f step=%.1f",
                    st.lastMovementDecision.c_str(), st.lastMovementDistanceM,
                    st.lastMovementStepM);
      emitEvent(cfg, eventlog::Kind::Movement, now(), gr.epochUtc, false, -1.0,
                md, gr.epochUtc);
    }
    st.movementPending =
        (mr.decision == trackpolicy::MovementDecision::MoveCandidate ||
         mr.decision == trackpolicy::MovementDecision::Moving);
    // Held candidates the policy threw away are LOST records: counted, never
    // silent. The previous sample is remembered for the derived-speed fallback.
    st.candidatesDiscarded += mr.discardedCount;
    st.hasPrevSample = true;
    st.prevSampleLat = gr.fix.latitude;
    st.prevSampleLon = gr.fix.longitude;
    st.prevSampleEpoch = gr.epochUtc;
    if (mr.reportAnchor) {
      ++st.stationarySends;
    } else {
      ++st.movingSends;
    }

    {
      char gnss[24];
      char comp[24];
      if (st.lastMovementGnssKmh < 0.0) {
        std::snprintf(gnss, sizeof(gnss), "n/a");
      } else {
        std::snprintf(gnss, sizeof(gnss), "%.1f", st.lastMovementGnssKmh);
      }
      if (st.lastMovementComputedKmh < 0.0) {
        std::snprintf(comp, sizeof(comp), "n/a");
      } else {
        std::snprintf(comp, sizeof(comp), "%.1f", st.lastMovementComputedKmh);
      }
      // A relocation is an INFERENCE from a clustered, direction-consistent
      // displacement, NOT proof of motion: a sustained systematic bias looks the
      // same. It is reported as inferred and never turns into moving mode.
      st.lastRelocationInferred =
          (mr.decision == trackpolicy::MovementDecision::RelocatedStationary);
      char note[192];
      std::snprintf(note, sizeof(note),
                    "movement decision: %s anchor=%.1f m step=%.1f m gnss=%s km/h "
                    "computed=%s km/h%s",
                    st.lastMovementDecision.c_str(), st.lastMovementDistanceM,
                    st.lastMovementStepM, gnss, comp,
                    st.lastRelocationInferred
                        ? " [INFERRED: clustered displacement, NOT motion PROOF]"
                        : "");
      reportStage(onStage, ctx, note);
    }

    // --- 3d) Turn detection FIRST: a real direction change must be known BEFORE
    // the record is selected, because a turn selects an extra record. A slow,
    // noisy bearing is never a turn (see trackpolicy::isTurn).
    if (!mr.reportAnchor) {
      if (st.haveLastFixForTurn && gr.epochUtc != 0 &&
          gr.epochUtc > st.lastFixEpochForTurn) {
        const double stepM = trackpolicy::haversineMeters(
            st.lastFixLat, st.lastFixLon, mf.lat, mf.lon);
        const double legBearing =
            trackpolicy::bearingDeg(st.lastFixLat, st.lastFixLon, mf.lat, mf.lon);
        const double secs =
            static_cast<double>(gr.epochUtc - st.lastFixEpochForTurn);
        const double derivedKmh = secs > 0.0 ? (stepM / secs) * 3.6 : -1.0;
        if (st.haveLastLeg &&
            trackpolicy::isTurn(trackpolicy::bearingDiffDeg(st.lastLegBearing,
                                                            legBearing),
                                stepM, derivedKmh, cfg.turnMinStepM,
                                cfg.turnMinSpeedKmh, cfg.turnMinBearingDeltaDeg)) {
          turnNow = true;
          ++st.turnRecords;
          // Force the NEXT sample to be due at once: a turn gets an extra point.
          st.lastSampleMs = nowMs - sampleIntervalMs;
        }
        st.lastLegBearing = legBearing;
        st.haveLastLeg = true;
      }
      st.lastFixLat = mf.lat;
      st.lastFixLon = mf.lon;
      st.lastFixEpochForTurn = gr.epochUtc;
      st.haveLastFixForTurn = true;
    }
    }  // end: movement filtering (only when the park anchor exists)

    // --- 3e) SELECT what to RECORD (a measurement is NOT a record) -----------
    // Refresh the production budget from MEASURED time. The interval is raised to
    // the longest send MEASURED so far, so production can never outrun the send
    // capacity that was actually achieved: on a slow link the record rate falls
    // automatically instead of filling the queue.
    if (!st.recordBudget.started) {
      st.recordBudget.burstCredits = cfg.recordBurstCredits;
      st.recordBudget.intervalMs = cfg.recordIntervalParkMs;
      (void)trackpolicy::refillRecordBudget(st.recordBudget, 0u);
      st.lastBudgetMs = nowMs;
    } else {
      const uint32_t budgetElapsed =
          trackpolicy::elapsedMs(nowMs, st.lastBudgetMs);
      st.lastBudgetMs = nowMs;
      st.recordBudget.burstCredits = cfg.recordBurstCredits;
      // The production interval is the MODE's record target, floored by the
      // MEASURED send capacity: on a fast link the MOVING target (5 s) is what
      // limits production, so the budget does NOT throttle the 5 s route target;
      // if a send MEASURED longer than the target, production drops to what the
      // transport actually delivered and the miss is REPORTED, never hidden.
      const uint32_t targetMs =
          (st.movement.moving || st.movementPending) ? cfg.recordIntervalMovingMs
                                                     : cfg.recordIntervalParkMs;
      st.recordBudget.intervalMs =
          st.maxSendDurationMs > targetMs ? st.maxSendDurationMs : targetMs;
      (void)trackpolicy::refillRecordBudget(st.recordBudget, budgetElapsed);
    }

    // The point THIS cycle reports: the fixed park ANCHOR (timestamp/speed
    // normalised) or the real accepted fix.
    trackpolicy::TrackPoint rp;
    if (mr.reportAnchor) {
      rp.lat = st.movement.anchorLat;
      rp.lon = st.movement.anchorLon;
      rp.epoch = gr.epochUtc;
      rp.speedValid = true;    // explicitly not moving
      rp.speedKmh = 0.0;
      rp.courseValid = false;  // omit a drifting bearing
      rp.altitudeValid = false;
      rp.filteredAnchor = true;
    } else {
      rp.lat = gr.fix.latitude;
      rp.lon = gr.fix.longitude;
      rp.epoch = gr.epochUtc;
      rp.speedValid = gr.fix.speedValid;
      rp.speedKmh = gr.fix.speedKmh;
      rp.courseValid = gr.fix.courseValid;
      rp.courseDeg = gr.fix.courseDeg;
      rp.altitudeValid = gr.fix.altitudeValid;
      rp.altitudeM = gr.fix.altitudeM;
      rp.filteredAnchor = false;
      // Carry the MEASUREMENT quality with the REAL fix (measurement -> queue ->
      // HTTP). A park-anchor copy does NOT carry it, because it is not a single
      // measurement. hdop/pdop are DOP values, never a metre accuracy.
      if (gr.sampleCount > 0) {
        rp.qualityValid = true;
        rp.hdop = gr.samples[0].hdop;
        rp.pdop = gr.samples[0].pdop;
        rp.qualityClass = static_cast<int>(gr.samples[0].qualityClass);
      }
    }

    const double sinceRecordM =
        st.hasRecord ? trackpolicy::haversineMeters(
                           st.lastRecordLat, st.lastRecordLon, rp.lat, rp.lon)
                     : 0.0;
    const uint32_t sinceRecordMs =
        st.hasRecord ? trackpolicy::elapsedMs(nowMs, st.lastRecordMs) : 0u;
    bool eligible = false;
    const char* why = "no new information";
    if (!st.hasRecord) {
      eligible = true;
      why = "first";
    } else if (turnNow && cfg.recordTurnPoints) {
      eligible = true;
      why = "turn";
    } else if (st.movement.moving && sinceRecordM >= cfg.recordMinDistanceM) {
      eligible = true;  // a MOVING distance step (route fidelity)
      why = "distance";
    } else if (sinceRecordMs >= st.recordBudget.intervalMs) {
      eligible = true;  // the steady interval (parked anchor / slow route)
      why = "interval";
    }

    // FAIR SENDING RULE (the class gates WHICH coordinate is queued, not only the
    // movement decision): a FAIR raw point may be recorded ONLY while the device is
    // in a GOOD-confirmed MOVING state, or when NO anchor exists yet (a raw accepted
    // measurement). While an anchor is ESTABLISHED and the device is NOT moving, a
    // FAIR raw jitter must NEVER enter the queue -- otherwise it would move the park
    // point on the map even though the anchor itself is unchanged.
    if (eligible && gr.goodAcceptedCount == 0u && st.anchor.hasAnchor &&
        !st.movement.moving) {
      eligible = false;
      why = "fair-while-parked";
    }

    if (!eligible) {
      // Measured, deliberately NOT recorded (a parked anchor copy carries no new
      // information). Counted so the decimation is visible.
      ++st.recordsDecimated;
    } else if (st.queue.count >= cfg.recordHighWaterMark) {
      // The queue already holds a backlog: producing MORE now would only overflow
      // it and overwrite the oldest route points, so production PAUSES. The point
      // is LOST -- and called by its name -- and a lost TURN point is visible
      // separately.
      ++st.recordsEliminated;
      if (turnNow) {
        ++st.turnPointsEliminated;
      }
      st.lastReason = "record ELIMINATED (queue at the high-water mark)";
    } else if (!trackpolicy::takeRecordCredit(st.recordBudget)) {
      // The production budget is spent: the point is NOT stored and is LOST (a
      // lost record, not a "deferred" one). Counted, with the reason.
      ++st.recordsEliminated;
      if (turnNow) {
        ++st.turnPointsEliminated;
      }
      st.lastReason = std::string("record ELIMINATED (production budget spent, ") +
                      why + "): the route point is LOST";
    } else {
      // The ORDERED history a confirmation/relocation releases goes in FIRST (the
      // held-back candidates), so the beginning of the route is not lost. Every
      // history record consumes a budget credit as well.
      for (uint8_t i = 0; i < mr.historyCount && i < 3; ++i) {
        if (mr.historyEpoch[i] == 0 ||
            mr.historyEpoch[i] <= st.lastRecordEpoch) {
          // The SAME measurement time is ONE point: a held candidate may already
          // have been stored (as the park anchor) before movement was confirmed, and
          // the confirmation also hands back the CURRENT sample as its last entry.
          // Storing it twice would duplicate the point and break FIFO monotonicity.
          continue;
        }
        if (st.queue.count >= cfg.recordHighWaterMark) {
          // The backlog brake also applies INSIDE a batch, so the queue can never
          // overshoot the high-water mark. The point is LOST and counted.
          ++st.recordsEliminated;
          continue;
        }
        if (!trackpolicy::takeRecordCredit(st.recordBudget)) {
          // The held-back history could not be stored: those points are LOST.
          ++st.recordsEliminated;
          break;
        }
        trackpolicy::TrackPoint hp;
        hp.lat = mr.historyLat[i];
        hp.lon = mr.historyLon[i];
        hp.epoch = mr.historyEpoch[i];
        hp.speedValid = mr.historySpeedValid[i];
        hp.speedKmh = mr.historySpeedKmh[i];
        hp.filteredAnchor = false;  // the held-back candidates are REAL samples
        (void)trackpolicy::queuePush(st.queue, hp);
        st.lastRecordEpoch = hp.epoch;  // the stored time advances monotonically
        ++st.routeRecords;
        ++st.realGnssRecords;
      }
      if (rp.epoch != 0 && rp.epoch <= st.lastRecordEpoch) {
        // This cycle's point is a measurement time that is ALREADY stored: it
        // carries no new information, so it is NOT stored again (and is counted as
        // such rather than being called lost).
        ++st.recordsDecimated;
      } else if (st.queue.count >= cfg.recordHighWaterMark) {
        // No room left in the backlog window: the point is LOST (counted) and the
        // last-record bookkeeping is NOT advanced, so the gap keeps measuring from
        // the last point that WAS stored.
        ++st.recordsEliminated;
        if (turnNow) {
          ++st.turnPointsEliminated;
        }
      } else {
        (void)trackpolicy::queuePush(st.queue, rp);
        ++st.routeRecords;
        // QUEUE event: prove a record was actually queued and expose the depth as
        // a coalesced min/max summary (bounded writes). Constant detail so the
        // repeats merge into ONE record.
        emitEvent(cfg, eventlog::Kind::Queue, now(), 0, /*coalescable=*/true,
                  static_cast<double>(st.queue.count), "queue");
        if (rp.filteredAnchor) {
          ++st.anchorFilteredRecords;
        } else {
          ++st.realGnssRecords;
        }
        // MEASURED record resolution: the interval between two SELECTED records.
        st.recordGapMs = sinceRecordMs;
        if (sinceRecordMs > st.maxRecordGapMs) {
          st.maxRecordGapMs = sinceRecordMs;
        }
        st.lastRecordMs = nowMs;
        st.hasRecord = true;
        st.lastRecordLat = rp.lat;
        st.lastRecordLon = rp.lon;
        st.lastRecordEpoch = rp.epoch;
        ++st.recordsSelected;
        char rec[176];
        std::snprintf(rec, sizeof(rec),
                      "record selected (%s): %.1f m / %lu s since the last record, "
                      "credits left %u, queue %u",
                      why, sinceRecordM,
                      static_cast<unsigned long>(sinceRecordMs / 1000u),
                      static_cast<unsigned>(st.recordBudget.credits),
                      static_cast<unsigned>(st.queue.count));
        reportStage(onStage, ctx, rec);
      }
    }
    st.queueDepth = st.queue.count;
    st.queuePushed = st.queue.pushed;
    st.queueDropped = st.queue.dropped;

    // Movement-confirmation timing (MEASURED: first candidate -> confirmation).
    if (mr.decision == trackpolicy::MovementDecision::MoveCandidate) {
      if (st.movementStartMs == 0) {
        st.movementStartMs = nowMs;
      }
    } else if (mr.decision == trackpolicy::MovementDecision::MovingConfirmed) {
      if (st.movementStartMs != 0) {
        st.lastMovementConfirmMs =
            trackpolicy::elapsedMs(nowMs, st.movementStartMs);
      }
      ++st.movementConfirms;
      st.movementStartMs = 0;
    }

    sampledFix = true;
    ++st.samplesAccepted;
    }  // end: a VALID fix was acquired this cycle
  }

  // --- 4) SEND: drain ONE queued record when the send gate is open ----------
  if (sendDue && st.queue.count > 0) {
    // --- 4a) Queue hygiene: refuse records that are no longer meaningful -----
    // A queued record is HISTORY and keeps its OWN GNSS time (never re-stamped as
    // a fresh measurement), but "history" must not become "unlimited": a record
    // older than cfg.maxQueuedAgeSec (measured against the CURRENT trusted UTC) is
    // refused and counted, so an outage can never stream arbitrarily stale points.
    if (cfg.maxQueuedAgeSec > 0 && st.haveReference) {
      const uint32_t nowUtc =
          trackpolicy::projectEpoch(st.refEpoch, st.refMs, now());
      if (nowUtc != 0) {
        const uint32_t refused = trackpolicy::queueDropAged(
            st.queue, nowUtc, cfg.maxQueuedAgeSec);
        st.queueAged += refused;
        if (refused > 0) {
          st.queueDepth = st.queue.count;
          char aged[176];
          std::snprintf(aged, sizeof(aged),
                        "queue hygiene: %lu stale record(s) REFUSED (older than "
                        "%lu s); the oldest kept point is never sent as if it "
                        "were current",
                        static_cast<unsigned long>(refused),
                        static_cast<unsigned long>(cfg.maxQueuedAgeSec));
          reportStage(onStage, ctx, aged);
        }
        if (st.queue.count == 0) {
          st.lastReason = "every queued record was stale; nothing to send";
          ++st.skipCount;
          return Step::NotDue;
        }
      }
    }

    // --- 4b) Bounded NETWORK recovery (SIM/registration/attach/PDP) ----------
    // The data link is verified BEFORE the TLS context is (re)provisioned, and a
    // failure is reported and RETRIED with a bounded backoff -- the modem is
    // NEVER reset and the APN is NEVER rewritten here.
    if (cfg.netRecoveryEnabled && !st.netReady) {
      reportStage(onStage, ctx, "verify the packet data link");
      netrecovery::Plan np = cfg.netPlan;
      np.commandTimeoutMs = cfg.commandTimeoutMs;
      np.retries = cfg.retries;
      const netrecovery::Result nr =
          netrecovery::run(at, now, delay, np, onStage, ctx);
      ++st.netRounds;
      st.lastNetOutcome = netrecovery::outcomeText(nr.outcome);
      st.lastNetStage = netrecovery::stageText(nr.failedStage);
      st.lastNetReason = nr.reason;
      // OBSERVATION of a REAL bounded verification (never the cached netReady):
      // only an outcome that was actually MEASURED becomes Yes/No. An
      // inconclusive/transient/desynced round stays Unknown and is never
      // reported as "no network".
      st.hasNetObservation = true;
      st.lastNetObservationMs = now();
      st.lastNetObservedReady = (nr.outcome == netrecovery::Outcome::Ready);
      switch (nr.outcome) {
        case netrecovery::Outcome::Ready:
        case netrecovery::Outcome::SimNotReady:
        case netrecovery::Outcome::NotRegistered:
        case netrecovery::Outcome::AttachFailed:
        case netrecovery::Outcome::NoPdpDefined:
        case netrecovery::Outcome::ActivationFailed:
          st.lastNetObservationKnown = true;
          break;
        default:
          st.lastNetObservationKnown = false;  // NotAttempted/CommandRejected/
                                               // BoundedRound/Desynced
          break;
      }
      if (at.desynchronized() || nr.desynced) {
        st.desynced = true;
        st.lastErrorClass = "AT_DESYNC";
        st.lastReason = "AT channel desynchronised during the network recovery";
        return Step::Desynced;
      }
      if (nr.ready) {
        st.netReady = true;
        char nl[176];
        std::snprintf(nl, sizeof(nl),
                      "data link ready (attached + PDP active): cid %d, "
                      "attach tries %u, activate tries %u, APN writes %u, "
                      "round %lu ms",
                      nr.cid, static_cast<unsigned>(nr.attachTries),
                      static_cast<unsigned>(nr.activateTries),
                      static_cast<unsigned>(nr.apnWrites),
                      static_cast<unsigned long>(nr.elapsedMs));
        reportStage(onStage, ctx, nl);
        emitEvent(cfg, eventlog::Kind::Net, now(), 0, false, -1.0,
                  "data-link ready");
      } else {
        st.lastErrorClass = "NETWORK";
        st.lastReason =
            std::string("network NOT ready (") +
            netrecovery::outcomeText(nr.outcome) + " at " +
            netrecovery::stageText(nr.failedStage) + "): " + nr.reason;
        noteHealth("NETWORK", st.lastReason);
        // The blocker is stated on the log as well: a silent retry would hide
        // WHICH layer (SIM / registration / attach / PDP) is missing.
        reportStage(onStage, ctx, st.lastReason.c_str());
        {
          char nrb[48];
          std::snprintf(nrb, sizeof(nrb), "not-ready %s",
                        netrecovery::outcomeText(nr.outcome));
          emitEvent(cfg, eventlog::Kind::Net, now(), 0, /*coalescable=*/true,
                    -1.0, nrb);
        }
        ++st.readyFailures;
        return Step::NotReady;  // bounded backoff; NO modem reset
      }
    }

    // Provision the TLS context ONCE from the trusted UTC (requires a reference).
    if (!st.contextVerified) {
      if (!st.haveReference) {
        st.lastReason = "no trusted UTC reference yet; cannot provision TLS";
        ++st.readyFailures;
        return Step::NotReady;
      }
      reportStage(onStage, ctx, "provision TLS context 2 (ISRG Root X1)");
      tlsctx::Plan tp;
      tp.contextId = cfg.sslCfgId;
      tp.caFileName = cfg.caFileName;
      tp.caPem = cfg.caPem;
      tp.caPemLen = cfg.caPemLen;
      tp.trustedEpochUtc = st.refEpoch;
      tp.commandTimeoutMs = cfg.commandTimeoutMs;
      tp.handshakeTimeoutMs = cfg.handshakeTimeoutMs;
      tp.handshakeTries = cfg.handshakeTries;
      tp.promptTimeoutMs = cfg.promptTimeoutMs;
      tp.certDownTimeoutMs = cfg.certDownTimeoutMs;
      tp.retries = cfg.retries;

      tlsctx::Result tr;
      tlsctx::runProvision(at, tp, tr, onStage, ctx);
      // OBSERVATION of a REAL provisioning/verification run. A failure or a
      // partial run is NOT proof that TLS is invalid, so only a COMPLETED
      // verification is definitive (Yes); everything else stays Unknown.
      st.hasTlsObservation = true;
      st.lastTlsObservationMs = now();
      st.lastTlsObservedVerified = tr.contextVerified && !tr.desynced;
      st.lastTlsObservationKnown = tr.contextVerified && !tr.desynced;
      if (at.desynchronized() || tr.desynced) {
        st.desynced = true;
        st.lastReason = "AT channel desynchronised during TLS provisioning";
        return Step::Desynced;
      }
      if (tr.needsTrustedTime || !tr.contextVerified) {
        st.lastReason = tr.reason.empty()
                            ? "TLS context 2 was not provisioned and verified"
                            : tr.reason;
        ++st.readyFailures;
        noteHealth("TLS", st.lastReason);
        emitEvent(cfg, eventlog::Kind::Tls, now(), 0, /*coalescable=*/true, -1.0,
                  "not_verified");
        return Step::NotReady;
      }
      st.contextVerified = true;
      st.clockReady = true;
      emitEvent(cfg, eventlog::Kind::Tls, now(), 0, false, -1.0,
                "context_verified");
    }

    // ONE startup web-root check (never repeated per send).
    if (cfg.rootCheckAtStartup && !st.rootChecked) {
      reportStage(onStage, ctx, "startup web-root check (once)");
      httpstest::Plan rp;
      rp.url = cfg.rootUrl;
      rp.sslCfgId = cfg.sslCfgId;
      rp.handshakeTimeoutMs = cfg.handshakeTimeoutMs;
      rp.handshakeTries = cfg.handshakeTries;
      rp.commandTimeoutMs = cfg.commandTimeoutMs;
      rp.urcTimeoutMs = cfg.urcTimeoutMs;
      rp.retries = cfg.retries;

      httpstest::Result rr;
      httpstest::run(at, rp, rr, onStage, ctx);
      if (at.desynchronized() || rr.desynced) {
        st.desynced = true;
        st.lastReason =
            "AT channel desynchronised during the startup web-root check";
        return Step::Desynced;
      }
      st.rootChecked = true;
      st.rootOk = rr.parsed && rr.status == 200;
      st.lastRootStatus = rr.parsed ? rr.status : -1;
      if (!st.rootOk) {
        st.lastReason =
            "the server web root did not answer HTTP 200 at startup; retrying";
        ++st.readyFailures;
        noteHealth("HTTP", st.lastReason);
        return Step::NotReady;
      }
    }

    // PEEK the OLDEST record (FIFO). It is removed ONLY after an accepted send,
    // so a network failure NEVER deletes a recorded point.
    trackpolicy::TrackPoint tp;
    if (!trackpolicy::queuePeek(st.queue, tp)) {
      st.lastReason = "the recording queue is empty";
      ++st.skipCount;
      return Step::NotDue;
    }

    gnsstime::FixSnapshot fx;
    fx.valid = true;
    fx.latitude = tp.lat;
    fx.longitude = tp.lon;
    fx.speedValid = tp.speedValid;
    fx.speedKmh = tp.speedKmh;
    fx.courseValid = tp.courseValid;
    fx.courseDeg = tp.courseDeg;
    fx.altitudeValid = tp.altitudeValid;
    fx.altitudeM = tp.altitudeM;
    fx.qualityValid = tp.qualityValid;
    fx.hdop = tp.hdop;
    fx.pdop = tp.pdop;
    fx.qualityClass = tp.qualityClass;

    reportStage(onStage, ctx, "send ONE position (https)");
    const uint32_t sendStartMs = now();
    posreport::Options po;
    po.rootUrl = cfg.rootUrl;
    po.baseUrl = cfg.ingestUrl;
    po.uniqueId = cfg.uniqueId;
    po.sslCfgId = cfg.sslCfgId;
    po.requireRootOk = false;  // the startup check already ran; never per send
    // Freshness was applied when the record was ACCEPTED; a queued route record
    // is history, so it is NOT re-aged here (0 = skip the age check).
    po.nowEpochUtc = 0;
    po.maxFixAgeSec = cfg.cadence.maxFixAgeSec;
    po.handshakeTimeoutMs = cfg.handshakeTimeoutMs;
    po.handshakeTries = cfg.handshakeTries;
    po.commandTimeoutMs = cfg.commandTimeoutMs;
    // SINGLE UART / SAMPLING PRIORITY (measured, NOT eliminated): there is no
    // documented concurrent AT command, so the +HTTPACTION wait blocks sampling.
    // Sampling priority is therefore applied at SCHEDULING level -- a due sample
    // is ALWAYS taken before the send in the same cycle -- and the wait uses the
    // DOCUMENTED URC timeout unchanged. The wait is deliberately NOT shortened:
    // an answer arriving after a shortened wait would leave stale input on the
    // line and desynchronise the channel, which is a WORSE failure than the gap.
    // The residual gap is MEASURED (sampleGapMs/maxSampleGapMs) and reported; it
    // is never declared absent.
    po.urcTimeoutMs = cfg.urcTimeoutMs;
    po.retries = cfg.retries;

    posreport::Result pr;
    posreport::run(at, po, fx, tp.epoch, pr, onStage, ctx);
    // Preserve the existing accounting for every real send attempt, including
    // transport failures/desyncs. A pre-existing authorization barrier returns
    // before transmission, so it must not fabricate an attempt or timestamp.
    if (!pr.blockedByAuthBarrier) {
      st.lastSendMs = sendStartMs;  // the send gate measures from the attempt
      st.hasSent = true;
      // MEASURED send duration: the capacity the record budget must respect.
      st.lastSendDurationMs = trackpolicy::elapsedMs(now(), sendStartMs);
      if (st.lastSendDurationMs > st.maxSendDurationMs) {
        st.maxSendDurationMs = st.lastSendDurationMs;
      }
      ++st.attemptCount;
      st.lastSentWasFilteredAnchor = tp.filteredAnchor;
    }

    if (at.desynchronized() || pr.desynced) {
      st.desynced = true;
      st.lastReason = "AT channel desynchronised while sending the position";
      return Step::Desynced;
    }

    // EXPERIMENTAL authorized-HTTP blocker: the transport refused the request
    // because an earlier experimental USERDATA header may still be installed and
    // its removal is NOT documented/verified. This is NOT a network failure --
    // retrying would loop forever against a transport that must refuse -- so it
    // is reported as a terminal blocker and the record stays queued.
    if (pr.blockedByAuthBarrier) {
      st.authBarrierTripped = true;
      st.lastHttpStatus = -1;
      st.lastErrorClass = "AUTH_BARRIER";
      st.lastReason =
          "experimental authorized HTTP header left an UNVERIFIED modem USERDATA "
          "state (cleanup undocumented, AT+HTTPTERM unverified); sending STOPPED "
          "-- not a network retry, queued records are kept";
      reportStage(onStage, ctx, st.lastReason.c_str());
      emitEvent(cfg, eventlog::Kind::Recovery, now(), 0, /*coalescable=*/true,
                -1.0, "auth_barrier");
      return Step::AuthBlocked;
    }

    st.lastHttpStatus = pr.parsed ? pr.status : -1;
    if (pr.parsed && pr.status == kAcceptedHttpStatus) {
      st.lastErrorClass.clear();
      noteHealth("OK", "position accepted (HTTP 200; a DB/map row is separate)");
      st.lastHttpEpoch = st.haveReference
                             ? trackpolicy::projectEpoch(st.refEpoch, st.refMs,
                                                         now())
                             : 0u;
      // ACCEPTED: only NOW is the record removed from the queue. ONLY an HTTP
      // 200 releases it -- a 4xx/5xx answer (an error page, a proxy failure, a
      // wrong path) must NOT delete a recorded point. This 200 is TRANSPORT
      // acceptance: the row in the server's database/map is verified SEPARATELY
      // and is never claimed here.
      (void)trackpolicy::queuePop(st.queue, tp);
      st.queueDepth = st.queue.count;
      // QUEUE event after an ACCEPTED send (the record left the queue).
      emitEvent(cfg, eventlog::Kind::Queue, now(), 0, /*coalescable=*/true,
                static_cast<double>(st.queue.count), "queue");
      // MEASURED send cadence + the ROUTE TARGET verdict (while MOVING). A gap
      // longer than the target plus the slack is counted as a MISS: the route
      // target is reported as met / not met, never silently assumed.
      if (st.hasAcceptedSend) {
        st.sendGapMs = trackpolicy::elapsedMs(now(), st.lastAcceptedSendMs);
        if (st.sendGapMs > st.maxSendGapMs) {
          st.maxSendGapMs = st.sendGapMs;
        }
        if (st.movement.moving &&
            st.sendGapMs > (cfg.cadence.movingSendIntervalSec * 1000u +
                            cfg.routeTargetSlackMs)) {
          ++st.routeTargetMisses;
        }
      }
      st.hasAcceptedSend = true;
      st.lastAcceptedSendMs = now();
      st.routeTargetMet = st.movement.moving && st.routeTargetMisses == 0 &&
                          st.successCount > 0;
      ++st.queueSent;
      ++st.successCount;
      st.consecutiveFailures = 0;
      st.lastReason =
          "the server accepted the position (HTTP 200; the DB/map record is "
          "verified separately)";
      char sr[128];
      std::snprintf(sr, sizeof(sr),
                    "send result: HTTP %d accepted (attempt %lu, accepted %lu, "
                    "queue %u)",
                    st.lastHttpStatus,
                    static_cast<unsigned long>(st.attemptCount),
                    static_cast<unsigned long>(st.successCount),
                    static_cast<unsigned>(st.queue.count));
      reportStage(onStage, ctx, sr);
      {
        char sev[48];
        std::snprintf(sev, sizeof(sev), "http=%d ms=%lu accepted",
                      st.lastHttpStatus,
                      static_cast<unsigned long>(
                          trackpolicy::elapsedMs(now(), sendStartMs)));
        // The send's own event utc is PROJECTED from the trusted reference (it is
        // not a measured fix time); the MEASUREMENT utc is the queued record's own
        // time. Both are carried SEPARATELY.
        emitEvent(cfg, eventlog::Kind::Send, now(), st.lastHttpEpoch, false, -1.0,
                  sev, tp.epoch, eventlog::kUtcProjected);
      }
      return Step::Sent;
    }

    // NOT ACCEPTED (including ANY non-200 status): the record STAYS at the head
    // and is retried with a bounded backoff. A status code alone never proves the
    // point reached the map/database, so it can never justify deleting it.
    if (!pr.parsed || pr.status == 0) {
      // TRANSPORT/CONNECTION class failure: either no status at all, or the
      // documented "failed before any HTTP response" status 0. The data link must
      // be RE-VERIFIED before the next attempt, so the cached "ready" verdict is
      // DROPPED -- it is never assumed to hold after a link-level failure.
      st.netReady = false;
      st.lastErrorClass = "NETWORK";
    } else if (pr.tlsTransportFailed) {
      // The module's OWN TLS/SSL error (e.g. A76XX 715 handshake, 710 session) is
      // kept as TLS: it is NOT an HTTP answer from the server and must never be
      // filed as one. ONLY the class changes here -- netReady is NOT dropped (a
      // TLS fault alone triggers no link re-verification), no PDP/GNSS reset and
      // no extra recovery is added, the record stays queued and the same bounded
      // backoff applies.
      st.lastErrorClass = "TLS";
    } else {
      st.lastErrorClass = "HTTP";
    }
    if (st.consecutiveFailures < 255) {
      ++st.consecutiveFailures;
    }
    ++st.sendRetries;
    ++st.httpFailures;
    st.queueDepth = st.queue.count;
    st.lastReason =
        pr.reason.empty() ? "the position request failed" : pr.reason;
    char sr[128];
    std::snprintf(sr, sizeof(sr),
                  "send result: HTTP %d NOT accepted (attempt %lu, failures %u, "
                  "kept in queue %u)",
                  st.lastHttpStatus,
                  static_cast<unsigned long>(st.attemptCount),
                  static_cast<unsigned>(st.consecutiveFailures),
                  static_cast<unsigned>(st.queue.count));
    reportStage(onStage, ctx, sr);
    {
      // COALESCE KEY = the CODE and the OUTCOME only. The measured duration is
      // DATA, not identity: it travels in the numeric metric (min/max over the
      // window) instead of the key text. With the duration in the key every
      // retry was textually unique, so identical failures never merged and each
      // one consumed a ring slot; a DIFFERENT code still keeps its own record.
      char sev[48];
      std::snprintf(sev, sizeof(sev), "http=%d kept", st.lastHttpStatus);
      const double durationMs = static_cast<double>(
          trackpolicy::elapsedMs(now(), sendStartMs));
      emitEvent(cfg, eventlog::Kind::Send, now(), 0, /*coalescable=*/true,
                durationMs, sev, tp.epoch);
    }
    return Step::BackoffWait;
  }

  // A sample was taken but nothing was sent this cycle.
  if (sampledFix) {
    st.lastReason = "sampled; waiting for the send interval";
  } else if (sendDue) {
    st.lastReason = "nothing queued to send";
  }
  ++st.skipCount;
  return Step::NotDue;
}

uint32_t nextWakeMs(const Config& cfg, const Status& st, uint32_t nowMs) {
  // The wait uses the SAME effective interval the gate used, so a backlog is
  // drained promptly instead of being parked for the full park interval.
  const bool backlogWaiting = st.queue.count >= cfg.backlogSendThreshold;
  const bool movingNow = st.movement.moving || st.movementPending;
  const uint32_t gateSec =
      backlogWaiting ? cfg.cadence.backlogSendIntervalSec
                     : (movingNow ? cfg.cadence.movingSendIntervalSec
                                  : cfg.cadence.sendIntervalSec);
  const uint32_t toSend = trackpolicy::timeUntilNextSendMs(
      nowMs, st.lastSendMs, st.hasSent, gateSec, cfg.maxSleepMs);
  const uint32_t si =
      st.movement.moving ? cfg.movingSampleIntervalMs : cfg.sampleIntervalMs;
  uint32_t toSample = 0;
  if (!st.hasSampled || si == 0) {
    toSample = 0;
  } else {
    const uint32_t el = trackpolicy::elapsedMs(nowMs, st.lastSampleMs);
    toSample = el >= si ? 0u : (si - el);
  }
  toSample = trackpolicy::clipWait(toSample, cfg.maxSleepMs);
  uint32_t waitMs = toSend < toSample ? toSend : toSample;
  if (waitMs == 0) {
    // min(toSend, toSample) == 0 means AT LEAST ONE of the two gates is ALREADY
    // satisfied (send allowed AND/OR sample due) -- NOT that both are. In that case
    // the NEXT step() has real work (a due send and/or a due sample; a due send with
    // an EMPTY queue also FORCES a sampling cycle), so the loop must return
    // PROMPTLY. Do NOT substitute the full no-fix RETRY interval here: that
    // silently throttled the MOVING/BACKLOG cadence to EXACTLY 30 s PER CYCLE
    // (MEASURED on the device: ~35.8 s between sends = 30.0 s + ~5.8 s of GNSS
    // acquisition + HTTP), far from the 5 s route target. A SHORT breath lets the
    // scheduler/console run without spinning while the next step() does the work.
    // (See test_next_wake_respects_the_gates_and_never_stalls and
    // test_run_uses_next_wake_and_never_parks_a_backlog.)
    waitMs = 1;
  }
  return trackpolicy::clipWait(waitMs, cfg.maxSleepMs);
}

void run(AtClient& at, at::NowFn now, at::DelayFn delay, const Config& cfg,
         Status& st, StageFn onStage, void* ctx) {
  for (;;) {
    const Step r = step(at, now, delay, cfg, st, onStage, ctx);

    uint32_t waitMs = 0;
    switch (r) {
      case Step::Sent:
      case Step::NotDue: {
        // Sleep until EITHER the next sample OR the next send is due (whichever
        // comes first), so sampling is never held back by the send interval.
        waitMs = nextWakeMs(cfg, st, now());
        break;
      }
      case Step::FixUnavailable:
        waitMs = cfg.fixRetryIntervalMs;
        break;
      case Step::FixSearch:
        // The bounded GNSS attempt continues: pause briefly so the scheduler can
        // service a due queue send between two slices.
        waitMs = cfg.gnssSlicePauseMs;
        break;
      case Step::NotReady:
        waitMs =
            trackpolicy::backoffMs(cfg.backoffBaseMs, cfg.backoffCapMs,
                                   st.readyFailures);
        break;
      case Step::BackoffWait:
        waitMs =
            trackpolicy::backoffMs(cfg.backoffBaseMs, cfg.backoffCapMs,
                                   st.consecutiveFailures);
        break;
      case Step::AuthBlocked: {
        // TERMINAL, EXPLICIT: an unverified header state is not a link fault, so
        // no network backoff and no desync recovery apply. The loop stops and
        // says why; the head record was never popped, so the queue is intact.
        st.authBarrierTripped = true;
        if (st.lastErrorClass.empty()) {
          st.lastErrorClass = "AUTH_BARRIER";
        }
        if (st.lastReason.empty()) {
          st.lastReason =
              "experimental authorized HTTP header left an UNVERIFIED modem "
              "USERDATA state; tracking STOPPED -- an explicit blocker, not a "
              "network retry";
        }
        reportStage(onStage, ctx, st.lastReason.c_str());
        emitEvent(cfg, eventlog::Kind::Recovery, now(), 0,
                  /*coalescable=*/true, -1.0, "auth_barrier_stop");
        return;  // no retry storm, no reboot loop, queued records preserved
      }
      case Step::Desynced: {
        // UNATTENDED TRACKING: a latched channel must not become a SILENT death.
        // Only BOUNDED, SAFE recovery is attempted: the stale input is DRAINED and
        // the link is re-proven with the fixed "AT" handshake (AtClient::tryResync)
        // -- no command is ever sent blindly on a latched channel, and NO GPIO or
        // modem power-cycle is available or performed. When every bounded round is
        // spent the loop does NOT stop: it ENTERS A COOLDOWN (the UART stays silent)
        // and retries the same bounded flow once the window expires.
        if (st.desyncCooldownActive) {
          // The countdown owns the state now: the channel is not touched here.
          waitMs = cfg.desyncCooldownSliceMs;
          delay(waitMs > 0 ? waitMs : 1);
          continue;
        }
        if (st.desyncRecoveries >= cfg.desyncRecoveryRounds) {
          // BURST SPENT -> COOLDOWN. The window is a FLAT cfg.desyncCooldownMs (no
          // growth), so the attempts per hour stay constant and bounded without a
          // reboot and without a permanent stop; the position queue and the Status
          // object are untouched (nothing is recreated). On expiry step() re-enters
          // the DESYNC gate, i.e. the bounded tryResync/verification runs BEFORE any
          // GNSS/net/TLS/health work -- and if it fails, normal tracking is NOT
          // entered (the latch is never ignored).
          st.desyncRecoveryExhausted = true;
          st.desyncCooldownActive = true;
          st.desyncCooldownStartMs = now();
          st.lastErrorClass = "AT_DESYNC";
          st.lastReason =
              "AT channel could not be re-verified by the bounded desync recovery "
              "(drain + verified handshake); tracking PAUSED for a cooldown, then "
              "the same bounded recovery is retried (no reboot, no blind retries)";
          reportStage(onStage, ctx, st.lastReason.c_str());
          emitEvent(cfg, eventlog::Kind::Recovery, now(), 0,
                    /*coalescable=*/true, -1.0,
                    "desync_recovery_exhausted -> cooldown");
          waitMs = cfg.desyncCooldownSliceMs;
          delay(waitMs > 0 ? waitMs : 1);
          continue;
        }
        ++st.desyncRecoveries;
        reportStage(onStage, ctx,
                    "desync: bounded drain + verified AT handshake (tryResync)");
        if (at.tryResync(cfg.gnssResyncTimeoutMs, cfg.gnssResyncTries)) {
          st.desynced = false;
          // RE-VERIFY everything that was proven earlier: after a channel fault a
          // cached readiness/TLS/link verdict is NOT trusted again.
          st.handshakeOk = false;
          st.gnssReadyCached = false;
          st.contextVerified = false;
          st.netReady = false;
          st.rootChecked = false;  // the ONE startup web-root check is redone
          st.gnssAttemptActive = false;
          st.lastReason =
              "AT channel re-verified after a desync; the readiness/TLS/data-link "
              "caches are invalidated and will be re-checked";
          reportStage(onStage, ctx, st.lastReason.c_str());
          emitEvent(cfg, eventlog::Kind::Recovery, now(), 0, false, -1.0,
                    "desync_reverified");
        } else {
          st.lastReason =
              "desync: the bounded drain/handshake could not re-verify the AT "
              "channel";
          reportStage(onStage, ctx, st.lastReason.c_str());
          emitEvent(cfg, eventlog::Kind::Recovery, now(), 0,
                    /*coalescable=*/true, -1.0, "desync_recovery_failed");
        }
        waitMs = trackpolicy::backoffMs(cfg.desyncRecoveryBackoffMs,
                                        cfg.backoffCapMs,
                                        static_cast<uint8_t>(
                                            st.desyncRecoveries - 1));
        delay(waitMs > 0 ? waitMs : 1);
        continue;  // next round: a re-verified link resumes, otherwise it cools
      }
      case Step::DesyncCooldown: {
        // SILENT wait: the UART is not touched. The wait is served in SHORT
        // slices so the console tick and the status cadence keep running while the
        // (capped) cooldown counts down; wrap-safe unsigned subtraction again.
        const uint32_t cooledMs = now() - st.desyncCooldownStartMs;
        const uint32_t remainingMs =
            cooledMs < cfg.desyncCooldownMs ? (cfg.desyncCooldownMs - cooledMs) : 0u;
        waitMs = remainingMs < cfg.desyncCooldownSliceMs ? remainingMs
                                                        : cfg.desyncCooldownSliceMs;
        break;
      }
      default:
        return;  // stop cleanly and report (AuthBlocked / unknown)
    }

    waitMs = trackpolicy::clipWait(waitMs, cfg.maxSleepMs);
    delay(waitMs > 0 ? waitMs : 1);
  }
}

}  // namespace tracker
