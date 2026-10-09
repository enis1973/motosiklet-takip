#include "tracker.h"

#include <cstdio>

#include "https_test.h"
#include "position_report.h"
#include "tls_context.h"

// ---------------------------------------------------------------------------
// Implementation notes (see the rules in tracker.h).
//  * One bounded cycle per step(): handshake -> acquire fix+UTC (GNSS) ->
//    provision TLS ctx 2 (once) -> ONE startup web-root check -> cadence gate ->
//    freshness -> send ONE position.
//  * The 60 s gate is evaluated BEFORE a needless GNSS acquisition once the
//    tracker is set up, so an idle loop does almost no AT work.
//  * Every sub-operation is bounded (AtClient / the reused modules). On a desync
//    the reused modules latch the channel and send NOTHING further, so step()
//    finishes at once and run() stops cleanly.
// ---------------------------------------------------------------------------

namespace tracker {

namespace {

void reportStage(StageFn fn, void* ctx, const char* name) {
  if (fn != nullptr) {
    fn(ctx, name);
  }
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
    case Step::BackoffWait:
      return "BACKOFF";
    case Step::NotReady:
      return "NOT_READY";
    case Step::Desynced:
      return "DESYNCED";
  }
  return "UNKNOWN";
}

Step step(AtClient& at, at::NowFn now, at::DelayFn delay, const Config& cfg,
          Status& st, StageFn onStage, void* ctx) {
  st.active = true;

  // --- 0) Desync guard: nothing may be sent on a lost channel --------------
  if (at.desynchronized()) {
    st.desynced = true;
    st.lastReason = "AT channel desynchronised; no further commands are sent";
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

  const bool needsSetup = !st.contextVerified || !st.haveReference;

  // --- 2) Cadence gate FIRST when already set up (avoid GNSS work) ---------
  if (!needsSetup) {
    const uint32_t nowMs = now();
    if (!trackpolicy::sendAllowed(nowMs, st.lastSendMs, st.hasSent,
                                  cfg.cadence.sendIntervalSec)) {
      st.lastReason = "waiting: at most one position per interval";
      ++st.skipCount;
      return Step::NotDue;
    }
  }

  // --- 3) Acquire a fresh fix + UTC (bounded; GNSS left ON on failure) ------
  reportStage(onStage, ctx, "acquire GNSS fix + UTC");
  gnsstime::Plan gp;
  gp.maxWaitMs = cfg.gnssMaxWaitMs;
  gp.pollIntervalMs = cfg.gnssPollIntervalMs;
  gp.readyWaitMs = cfg.gnssReadyWaitMs;
  gp.probeTimeoutMs = cfg.gnssProbeTimeoutMs;
  gp.maxProbeRounds = cfg.gnssMaxProbeRounds;
  // The controlled recovery power-cycle is allowed at most ONCE per tracker
  // lifetime: the budget lives in Status (it survives across step() calls) and is
  // consumed the moment a recovery actually runs. This is the ONE difference from
  // the successful tracktest that previously kept the engine stuck.
  gp.allowRecovery = cfg.gnssAllowRecovery && st.gnssRecoveryAvailable;
  gp.commandTimeoutMs = cfg.commandTimeoutMs;
  gp.powerTimeoutMs = cfg.powerTimeoutMs;
  gp.retries = cfg.retries;
  gp.maxResyncs = cfg.gnssMaxResyncs;
  gp.resyncTimeoutMs = cfg.gnssResyncTimeoutMs;
  gp.resyncTries = cfg.gnssResyncTries;
  gp.captureFix = true;  // this module needs the position

  gnsstime::Result gr;
  gnsstime::run(at, now, delay, gp, gr, onStage, ctx);

  // Surface the (coordinate-free) acquisition diagnostics on every cycle, even
  // on a desync, so a long wait can be explained from the serial log alone.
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
  st.gnssInitialPowerState = gr.initialPowerState;
  st.gnssPowerOnSent = gr.powerOnSent;
  st.gnssPowerOnOutcome = gr.powerOnOutcome;
  st.gnssReadyUrc = gr.readyUrcSeen;
  st.gnssProbeAnswered = gr.probeAnswered;
  st.gnssProbeCgps = gr.probeCgpsOutcome;
  st.gnssProbeCgnss = gr.probeCgnssOutcome;
  st.gnssErrorStorm = gr.errorStorm;
  if (gr.recoveryUsed) {
    // Spend the budget for the WHOLE tracker lifetime: a boot performs at most
    // one controlled power-cycle, never one per loop.
    st.gnssRecoveryAvailable = false;
    st.gnssRecoveryUsed = true;
  }

  if (at.desynchronized() || gr.desynced) {
    st.desynced = true;
    st.lastReason = "AT channel desynchronised during GNSS acquisition";
    return Step::Desynced;
  }
  if (!gr.timeFound || !gr.fix.valid) {
    // Honest reporting: a readiness that could NOT be verified (or a repeated
    // terminal ERROR) is NOT the same as "no satellite fix yet". It is retried
    // with a bounded, increasing backoff instead of a flat retry, and the engine
    // is prepared again -- never a permanent stop, never a reset loop.
    if (!gr.engineReady || gr.errorStorm) {
      st.lastReason = gr.reason.empty()
                          ? std::string("the GNSS engine is not ready")
                          : gr.reason;
      ++st.readyFailures;
      return Step::NotReady;  // bounded re-prepare + backoff
    }
    st.lastReason =
        "no valid GNSS fix/UTC yet; the GNSS engine stays ON and the bounded "
        "search is retried";
    ++st.skipCount;
    return Step::FixUnavailable;  // NOT a permanent stop
  }

  // The running UTC reference is refreshed from EVERY valid fix, so later fixes
  // are judged against the CURRENT time (never the first startup epoch).
  st.haveReference = true;
  st.refEpoch = gr.epochUtc;
  st.refMs = now();
  st.lastFixEpoch = gr.epochUtc;

  // --- 4) Provision the TLS context ONCE from the trusted UTC --------------
  if (!st.contextVerified) {
    reportStage(onStage, ctx, "provision TLS context 2 (ISRG Root X1)");
    tlsctx::Plan tp;
    tp.contextId = cfg.sslCfgId;
    tp.caFileName = cfg.caFileName;
    tp.caPem = cfg.caPem;
    tp.caPemLen = cfg.caPemLen;
    tp.trustedEpochUtc = st.refEpoch;  // set/verify the modem clock from GNSS UTC
    tp.commandTimeoutMs = cfg.commandTimeoutMs;
    tp.handshakeTimeoutMs = cfg.handshakeTimeoutMs;
    tp.handshakeTries = cfg.handshakeTries;
    tp.promptTimeoutMs = cfg.promptTimeoutMs;
    tp.certDownTimeoutMs = cfg.certDownTimeoutMs;
    tp.retries = cfg.retries;

    tlsctx::Result tr;
    tlsctx::runProvision(at, tp, tr, onStage, ctx);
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
      return Step::NotReady;
    }
    st.contextVerified = true;
    st.clockReady = true;
  }

  // --- 5) ONE startup web-root check (never repeated per send) --------------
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
      return Step::NotReady;
    }
  }

  // --- 6) Final cadence gate (safety) --------------------------------------
  const uint32_t nowMs = now();
  if (!trackpolicy::sendAllowed(nowMs, st.lastSendMs, st.hasSent,
                                cfg.cadence.sendIntervalSec)) {
    st.lastReason = "waiting: at most one position per interval";
    ++st.skipCount;
    return Step::NotDue;
  }

  // --- 7) Freshness against the CURRENT reference --------------------------
  const uint32_t nowEpoch =
      trackpolicy::projectEpoch(st.refEpoch, st.refMs, nowMs);
  const trackpolicy::FixFreshness freshness =
      trackpolicy::classifyFix(gr.epochUtc, nowEpoch, cfg.cadence);
  if (!trackpolicy::isFresh(freshness)) {
    st.lastReason =
        "the fix is not fresh relative to the current reference; nothing sent";
    ++st.skipCount;
    return Step::FixUnavailable;
  }

  // --- 7b) Stationary filter: choose WHICH point to report ------------------
  // A stationary receiver still jitters; pin it to an anchor (advancing only the
  // timestamp) so no fake line is drawn, and accept a new position only when
  // movement is proven (speed >= threshold, or two consistent fixes outside the
  // radius). Altitude/bearing are never used as movement evidence.
  trackpolicy::MovementFix mf;
  mf.lat = gr.fix.latitude;
  mf.lon = gr.fix.longitude;
  mf.speedValid = gr.fix.speedValid;
  mf.speedKmh = gr.fix.speedKmh;
  mf.epoch = gr.epochUtc;
  trackpolicy::MovementThresholds mth;
  mth.anchorRadiusM = cfg.anchorRadiusM;
  mth.gnssMoveSpeedKmh = cfg.gnssMoveSpeedKmh;
  mth.computedMoveMinKmh = cfg.computedMoveMinKmh;
  mth.pairMinM = cfg.pairMinM;
  mth.clusterMaxM = cfg.clusterMaxM;
  mth.movingExitKmh = cfg.movingExitKmh;

  // --- 7a) FIRST anchor: median of THREE quality fixes (never a single fix) --
  // A position that failed the quality gate never reaches here (gnss_time only
  // returns quality fixes), so every fix below is a vetted sample.
  if (!st.anchorBuild.hasAnchor) {
    double aLat = 0.0;
    double aLon = 0.0;
    if (!trackpolicy::buildAnchor(mf, cfg.anchorRadiusM, st.anchorBuild, aLat,
                                  aLon)) {
      char note[80];
      std::snprintf(note, sizeof(note), "anchor building: %u/3 quality fixes",
                    static_cast<unsigned>(st.anchorBuild.count));
      reportStage(onStage, ctx, note);
      st.lastMovementDecision = "PENDING-ANCHOR";
      st.lastReason = "building the first anchor from quality fixes";
      ++st.skipCount;
      return Step::FixUnavailable;  // nothing is sent until an anchor exists
    }
    // Seed the movement state with the median anchor.
    st.movement.hasAnchor = true;
    st.movement.anchorLat = aLat;
    st.movement.anchorLon = aLon;
    reportStage(onStage, ctx, "anchor established (median of 3 quality fixes)");
  }

  const trackpolicy::MovementResult mr =
      trackpolicy::evaluateMovement(mf, mth, st.movement);
  st.lastMovementDecision = trackpolicy::movementDecisionText(mr.decision);
  st.lastMovementDistanceM = mr.distanceFromAnchorM;
  st.lastMovementStepM = mr.stepDistanceM;
  st.lastMovementGnssKmh = mr.gnssSpeedKmh;
  st.lastMovementComputedKmh = mr.computedSpeedKmh;
  if (mr.reportAnchor) {
    ++st.stationarySends;
  } else {
    ++st.movingSends;
  }

  // Log ONLY the decision, the distances (m) and the speeds (km/h) -- never a
  // coordinate, URL, IMEI or secret.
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
    char note[160];
    std::snprintf(note, sizeof(note),
                  "movement decision: %s anchor=%.1f m step=%.1f m gnss=%s km/h "
                  "computed=%s km/h",
                  st.lastMovementDecision.c_str(), st.lastMovementDistanceM,
                  st.lastMovementStepM, gnss, comp);
    reportStage(onStage, ctx, note);
  }

  // Build the snapshot actually reported: the fixed ANCHOR (timestamp advances,
  // speed forced to 0, no bearing/altitude) or the real, accepted fix.
  gnsstime::FixSnapshot outFix;
  outFix.valid = true;
  if (mr.reportAnchor) {
    outFix.latitude = st.movement.anchorLat;
    outFix.longitude = st.movement.anchorLon;
    outFix.speedValid = true;      // explicitly not moving
    outFix.speedKmh = 0.0;
    outFix.courseValid = false;    // omit a drifting bearing
    outFix.altitudeValid = false;  // omit a drifting altitude
  } else {
    outFix = gr.fix;               // the real accepted fix, validity flags kept
  }

  // --- 8) Send exactly ONE position (no per-send web-root request) ---------
  reportStage(onStage, ctx, "send ONE position (https)");
  const uint32_t sendStartMs = now();
  posreport::Options po;
  po.rootUrl = cfg.rootUrl;
  po.baseUrl = cfg.ingestUrl;
  po.uniqueId = cfg.uniqueId;
  po.sslCfgId = cfg.sslCfgId;
  po.requireRootOk = false;  // the startup check already ran; never per send
  po.nowEpochUtc = nowEpoch;
  po.maxFixAgeSec = cfg.cadence.maxFixAgeSec;
  po.handshakeTimeoutMs = cfg.handshakeTimeoutMs;
  po.handshakeTries = cfg.handshakeTries;
  po.commandTimeoutMs = cfg.commandTimeoutMs;
  po.urcTimeoutMs = cfg.urcTimeoutMs;
  po.retries = cfg.retries;

  posreport::Result pr;
  posreport::run(at, po, outFix, gr.epochUtc, pr, onStage, ctx);
  st.lastSendMs = sendStartMs;  // the 60 s gate measures from the attempt
  st.hasSent = true;
  ++st.attemptCount;

  if (at.desynchronized() || pr.desynced) {
    st.desynced = true;
    st.lastReason = "AT channel desynchronised while sending the position";
    return Step::Desynced;
  }

  st.lastHttpStatus = pr.parsed ? pr.status : -1;
  if (pr.parsed && pr.status >= 100 && pr.status <= 599) {
    ++st.successCount;
    st.consecutiveFailures = 0;
    st.lastReason = "the server accepted the position (HTTP " +
                    std::to_string(pr.status) + ")";
    return Step::Sent;
  }

  if (st.consecutiveFailures < 255) {
    ++st.consecutiveFailures;
  }
  st.lastReason =
      pr.reason.empty() ? "the position request failed" : pr.reason;
  return Step::BackoffWait;
}

void run(AtClient& at, at::NowFn now, at::DelayFn delay, const Config& cfg,
         Status& st, StageFn onStage, void* ctx) {
  for (;;) {
    const Step r = step(at, now, delay, cfg, st, onStage, ctx);

    uint32_t waitMs = 0;
    switch (r) {
      case Step::Sent:
      case Step::NotDue:
        waitMs = trackpolicy::timeUntilNextSendMs(
            now(), st.lastSendMs, st.hasSent, cfg.cadence.sendIntervalSec,
            cfg.maxSleepMs);
        if (waitMs == 0) {
          waitMs = cfg.fixRetryIntervalMs;  // never spin
        }
        break;
      case Step::FixUnavailable:
        waitMs = cfg.fixRetryIntervalMs;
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
      case Step::Desynced:
      default:
        return;  // stop cleanly and report; NO automatic reboot loop
    }

    waitMs = trackpolicy::clipWait(waitMs, cfg.maxSleepMs);
    delay(waitMs > 0 ? waitMs : 1);
  }
}

}  // namespace tracker
