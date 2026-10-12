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
  // Collect the MATCHED quality samples ONE anchor window needs, inside the SAME
  // bounded acquisition: five distinct GNSS times must not cost five separate
  // (10-minute) attempts. The array cap is the estimator's own hard bound.
  // ONE verified sample per bounded call. It is handed to the PERSISTENT
  // estimator IMMEDIATELY (below), and the NEXT call collects the next distinct
  // GNSS time. Waiting for all `cfg.anchor.sampleGoal` samples inside ONE call
  // would hold every already-collected sample until the whole acquisition budget
  // (10 min) ran out -- exactly in the poor-quality conditions where samples are
  // scarce. The "5 DISTINCT GNSS times" rule is enforced ACROSS calls by the
  // estimator, never by one call's budget.
  gp.qualitySampleGoal = 1;
  gp.maxQualitySamples = trackpolicy::kMaxAnchorSamples;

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

  // Anchor-estimation counters are surfaced on EVERY cycle (also when the cycle
  // ends before the anchor step), so a device that can never pair a position with
  // its quality -- or that keeps re-reading ONE GNSS time -- says so out loud
  // instead of looking like a silent "no fix".
  st.anchorSamplesAccepted += gr.sampleCount;
  st.anchorDuplicates += gr.duplicateTimeSkipped;
  st.anchorUnmatched += gr.unmatchedRejected;

  // --- Feed the MATCHED samples into the PERSISTENT estimator IMMEDIATELY -----
  // This happens BEFORE the desync / "no valid fix" guards and BEFORE TLS
  // provisioning, the startup web-root check and the cadence / freshness gates.
  // A matched sample is the most expensive thing this firmware produces (a fresh
  // GNSS time plus a quality-gated AT+CGNSSINFO answer inside a bounded window):
  // feeding it only at the anchor step would silently DISCARD every sample of a
  // cycle that failed LATER for an unrelated, transient reason. The anchor is
  // therefore final the moment its window completes, whatever happens next in
  // that same cycle. Feeding stops once the anchor exists (it could not change
  // it), so the movement policy keeps ownership of the anchor from then on.
  if (!st.anchor.hasAnchor && gr.sampleCount > 0) {
    double aLat = 0.0;
    double aLon = 0.0;
    trackpolicy::AnchorEstimate est;
    const uint16_t repeatsBefore = st.anchor.duplicates;
    for (uint8_t i = 0; i < gr.sampleCount; ++i) {
      trackpolicy::AnchorSample smp;
      smp.lat = gr.samples[i].latitude;
      smp.lon = gr.samples[i].longitude;
      smp.epoch = gr.samples[i].epoch;
      smp.hdop = gr.samples[i].hdop;
      est = trackpolicy::feedAnchorSample(smp, now(), cfg.anchor, st.anchor,
                                          aLat, aLon);
      if (est.outcome == trackpolicy::AnchorOutcome::Established) {
        // Seed the movement policy ONCE, at the moment the anchor becomes final;
        // it is never overwritten by this estimator again.
        st.movement.hasAnchor = true;
        st.movement.anchorLat = aLat;
        st.movement.anchorLon = aLon;
        break;
      }
    }

    // A repeat refused by the ESTIMATOR (the same GNSS time re-measured in a LATER
    // call) is surfaced as well: `gr.duplicateTimeSkipped` only covers repeats
    // inside ONE call, so a device that keeps re-reading one time would otherwise
    // report "duplicates 0" forever.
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

    // Coordinate-free progress or an HONEST failure (never a guessed coordinate).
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

  // --- 3b) No anchor yet -> do NOT spend this cycle on the SEND preparation ---
  // While the anchor is still being assembled there is nothing to send, so TLS
  // provisioning and the startup web-root check are NOT repeated here: they would
  // only delay the next sample (each of them is several AT round-trips, the root
  // check a whole HTTPS GET). The cycle returns at once and the next call takes
  // the next distinct sample. The two steps still run -- exactly once -- on the
  // cycle in which the anchor finally exists.
  if (!st.anchor.hasAnchor) {
    st.lastMovementDecision = "PENDING-ANCHOR";
    st.lastReason = "estimating the first anchor from matched quality samples";
    ++st.skipCount;
    return Step::FixUnavailable;  // nothing is sent until an anchor exists
  }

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

  // --- 7a) The anchor exists (checked already in 3b) -------------------------
  // The samples were fed into the PERSISTENT estimator right after the
  // acquisition, and the 3b guard above returned early while no anchor existed,
  // so reaching this point means the anchor is final AND its movement seed is in
  // place -- even when it became final in an EARLIER cycle that failed later.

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
    // The HTTP result of THIS send, coordinate-free: never the URL, never a body.
    {
      char sr[112];
      std::snprintf(sr, sizeof(sr),
                    "send result: HTTP %d accepted (attempt %lu, accepted %lu)",
                    st.lastHttpStatus,
                    static_cast<unsigned long>(st.attemptCount),
                    static_cast<unsigned long>(st.successCount));
      reportStage(onStage, ctx, sr);
    }
    return Step::Sent;
  }

  if (st.consecutiveFailures < 255) {
    ++st.consecutiveFailures;
  }
  st.lastReason =
      pr.reason.empty() ? "the position request failed" : pr.reason;
  {
    char sr[112];
    std::snprintf(sr, sizeof(sr),
                  "send result: HTTP %d NOT accepted (attempt %lu, failures %u)",
                  st.lastHttpStatus,
                  static_cast<unsigned long>(st.attemptCount),
                  static_cast<unsigned>(st.consecutiveFailures));
    reportStage(onStage, ctx, sr);
  }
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
