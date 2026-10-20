#include "gnss_time.h"

#include <cstdint>
#include <cstdio>

#include "parsers.h"

// ---------------------------------------------------------------------------
// Implementation notes (see the rules in gnss_time.h):
//   * the readiness sequence is EXACTLY the project's verified flow
//     (parsers::GnssReadyFlow), driven with the same AT commands as
//     diagnostics.cpp: AT+CGNSSPWR? -> (AT+CGNSSPWR=1) -> bounded READY wait ->
//     AT+CGPSINFO + AT+CGNSSINFO probes -> (at most one recovery power-cycle);
//   * the READY wait uses AtClient::waitForLine(), which never latches a desync;
//   * AT+CGPSINFO is then polled and only a VALID calendar date/time becomes a
//     Unix epoch. Coordinates are parsed for validity but NEVER copied out,
//     logged or transmitted;
//   * the whole search is bounded by Plan::maxWaitMs (default 120000 ms);
//   * after a lost-sync latch NOTHING further is sent.
// ---------------------------------------------------------------------------

namespace gnsstime {

namespace {

void reportStage(StageFn fn, void* ctx, const char* name) {
  if (fn != nullptr) {
    fn(ctx, name);
  }
}

bool allDigits(const std::string& s) {
  if (s.empty()) {
    return false;
  }
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] < '0' || s[i] > '9') {
      return false;
    }
  }
  return true;
}

int two(const std::string& s, size_t p) {
  return (s[p] - '0') * 10 + (s[p + 1] - '0');
}

bool leapYear(int y) {
  return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

int daysInMonth(int y, int m) {
  static const int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m < 1 || m > 12) {
    return 0;
  }
  if (m == 2) {
    return leapYear(y) ? 29 : 28;
  }
  return kDays[m - 1];
}

// Days from 1970-01-01 (Howard Hinnant's days_from_civil). Pure, timezone-free.
int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= (m <= 2u);
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153u * (m + (m > 2u ? -3u : 9u)) + 2u) / 5u + d - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

parsers::GnssCmdOutcome commandOutcome(bool ok, at::Status st) {
  if (ok) {
    return parsers::GnssCmdOutcome::Accepted;
  }
  if (st == at::Status::ModemError) {
    return parsers::GnssCmdOutcome::Rejected;
  }
  return parsers::GnssCmdOutcome::NotAccepted;
}

parsers::GnssProbeOutcome probeOutcome(bool ok, at::Status st, bool wellFormed) {
  if (ok && wellFormed) {
    return parsers::GnssProbeOutcome::Answered;
  }
  if (st == at::Status::ModemError) {
    return parsers::GnssProbeOutcome::Rejected;
  }
  return parsers::GnssProbeOutcome::Inconclusive;
}

// Safe, raw-free ranks for the two readiness probes (never the raw answer).
int probeOutcomeRank(parsers::GnssProbeOutcome o) {
  switch (o) {
    case parsers::GnssProbeOutcome::Answered:
      return 1;
    case parsers::GnssProbeOutcome::Rejected:
      return 0;
    default:
      return 2;  // Inconclusive
  }
}

const char* probeRankText(int p) {
  switch (p) {
    case 1:
      return "answered";
    case 0:
      return "rejected";
    case 2:
      return "inconclusive";
    default:
      return "none";
  }
}

const char* powerRankText(int s) {
  switch (s) {
    case 1:
      return "ON";
    case 0:
      return "OFF";
    default:
      return "unknown";
  }
}

bool handshake(AtClient& at, const Plan& plan, StageFn onStage, void* ctx,
               bool& desynced, std::string& reason) {
  reportStage(onStage, ctx, "AT handshake");
  std::string response;
  bool ok = false;
  for (uint8_t attempt = 0; attempt < 5; ++attempt) {
    if (at.send("AT", response, plan.commandTimeoutMs, 0)) {
      ok = true;
      break;
    }
    if (at.desynchronized()) {
      break;
    }
  }
  if (!ok) {
    desynced = at.desynchronized();
    reason = desynced ? "no AT reply; the channel is desynchronised"
                      : "no AT reply from the modem";
    return false;
  }
  std::string echo;
  (void)at.send("ATE0", echo, plan.commandTimeoutMs, 1);
  return true;
}

}  // namespace

bool gnssUtcToEpoch(const std::string& date, const std::string& time,
                    uint32_t& outEpoch) {
  outEpoch = 0;
  if (date.size() != 6 || !allDigits(date)) {
    return false;
  }
  const int dd = two(date, 0);
  const int mm = two(date, 2);
  const int yy = two(date, 4);
  if (yy < 24 || yy > 69) {
    return false;  // accept only 2024..2069; never invent a date
  }
  const int year = 2000 + yy;
  if (mm < 1 || mm > 12 || dd < 1 || dd > daysInMonth(year, mm)) {
    return false;
  }
  if (time.size() < 6) {
    return false;
  }
  const std::string hhmmss = time.substr(0, 6);
  if (!allDigits(hhmmss)) {
    return false;
  }
  const int hh = two(hhmmss, 0);
  const int mi = two(hhmmss, 2);
  const int ss = two(hhmmss, 4);
  if (hh > 23 || mi > 59 || ss > 59) {
    return false;
  }
  const int64_t days = daysFromCivil(year, static_cast<unsigned>(mm),
                                     static_cast<unsigned>(dd));
  const int64_t epoch = days * 86400 + hh * 3600 + mi * 60 + ss;
  if (epoch < 0 || epoch > 0xFFFFFFFFLL) {
    return false;
  }
  outEpoch = static_cast<uint32_t>(epoch);
  return true;
}

void run(AtClient& at, at::NowFn now, at::DelayFn delay, const Plan& plan,
         Result& out, StageFn onStage, void* ctx) {
  out = Result();
  out.ran = true;

  const uint32_t start = now();
  const uint32_t deadline = start + plan.maxWaitMs;
  const auto expired = [&]() -> bool {
    return static_cast<int32_t>(deadline - now()) <= 0;
  };
  const auto remaining = [&]() -> uint32_t {
    const int32_t left = static_cast<int32_t>(deadline - now());
    return left > 0 ? static_cast<uint32_t>(left) : 0u;
  };

  // Bounded, SAFE recovery from a lost-sync latch (see the Plan comments). It is
  // used wherever a transient timeout must not be turned into a permanent stop.
  // It drains stale input and re-proves the link with a fixed "AT"; on failure
  // the latch stays set and nothing further is transmitted.
  uint8_t resyncsLeft = plan.maxResyncs;
  const auto recover = [&]() -> bool {
    if (!at.desynchronized()) {
      return true;  // nothing to recover
    }
    if (resyncsLeft == 0) {
      return false;  // the bounded recovery budget is exhausted
    }
    --resyncsLeft;
    reportStage(onStage, ctx, "GNSS AT resync (bounded drain + re-handshake)");
    if (at.tryResync(plan.resyncTimeoutMs, plan.resyncTries)) {
      ++out.resyncs;
      return true;
    }
    return false;
  };

  // Readiness diagnostic: capture the FIRST power-state reading and whether the
  // power-on command was actually transmitted, so a "not ready" outcome can be
  // explained WITHOUT logging any raw answer.
  bool capturedInitialPower = false;

  // --- 1) Bounded AT handshake ---------------------------------------------
  {
    bool hsDesync = false;
    std::string hsReason;
    bool hsOk = handshake(at, plan, onStage, ctx, hsDesync, hsReason);
    if (!hsOk && at.desynchronized() && recover()) {
      // The link was re-verified after a transient failure: retry the FIXED
      // handshake exactly once more (bounded by the recovery budget).
      hsOk = handshake(at, plan, onStage, ctx, hsDesync, hsReason);
    }
    if (!hsOk) {
      out.desynced = hsDesync;
      out.reason = hsReason;
      return;
    }
    out.handshakeOk = true;
  }
  if (at.desynchronized()) {
    if (!recover()) {
      out.desynced = true;
      out.reason = "AT channel could not be re-verified after the handshake";
      return;
    }
  }

  // --- 2) The project's verified GNSS readiness flow -----------------------
  if (plan.readinessVerified) {
    // The caller already VERIFIED the engine ready earlier in this boot, so the
    // bounded readiness sequence below is SKIPPED: re-running it for every sample
    // would only add AT round-trips and READY waits. On a cold boot, a terminal
    // ERROR, a power loss or a restart the caller CLEARS this flag and the full
    // flow runs again with the same bounds. Recovery/desync are unchanged.
    out.engineReady = true;
    out.readinessText = "ready (cached: verified earlier in this boot)";
  } else {
  reportStage(onStage, ctx, "GNSS readiness (verified flow)");
  parsers::GnssReadyPlan rp;
  rp.readyWaitMs = plan.readyWaitMs;
  rp.offConfirmWaitMs = plan.offConfirmWaitMs;
  rp.probeTimeoutMs = plan.probeTimeoutMs;
  rp.maxProbeRounds = plan.maxProbeRounds;
  rp.maxOffConfirmAttempts = plan.maxOffConfirmAttempts;
  rp.allowRecovery = plan.allowRecovery;

  parsers::GnssReadyFlow flow(rp);
  bool readyInAnswer = false;

  while (!flow.finished()) {
    if (at.desynchronized()) {
      if (recover()) {
        continue;  // re-verified: re-run the current action
      }
      out.desynced = true;
      out.reason =
          "channel could not be re-verified during the GNSS readiness flow";
      return;
    }
    if (expired()) {
      break;  // the hard cap also covers readiness
    }

    switch (flow.action()) {
      case parsers::GnssReadyAction::QueryPowerState:
      case parsers::GnssReadyAction::ConfirmPowerOff: {
        std::string resp;
        parsers::GnssPowerState state = parsers::GnssPowerState::Unknown;
        if (at.send("AT+CGNSSPWR?", resp, plan.commandTimeoutMs, plan.retries)) {
          state = parsers::parseGnssPowerState(resp);
        }
        if (at.desynchronized()) {
          break;  // outer loop attempts a bounded resync; do not feed a lost-sync result
        }
        if (!capturedInitialPower &&
            flow.action() == parsers::GnssReadyAction::QueryPowerState) {
          capturedInitialPower = true;
          out.initialPowerState = (state == parsers::GnssPowerState::On)
                                      ? 1
                                      : (state == parsers::GnssPowerState::Off ? 0
                                                                               : -1);
        }
        flow.feedPowerState(state);
        break;
      }

      case parsers::GnssReadyAction::SendPowerOn:
      case parsers::GnssReadyAction::SendPowerOnAgain: {
        std::string resp;
        const bool ok =
            at.send("AT+CGNSSPWR=1", resp, plan.powerTimeoutMs, plan.retries);
        if (at.desynchronized()) {
          break;  // bounded resync; do not feed a lost-sync result
        }
        out.powerOnSent = true;
        {
          const parsers::GnssCmdOutcome oc = commandOutcome(ok, at.lastStatus());
          out.powerOnOutcome = (oc == parsers::GnssCmdOutcome::Accepted)
                                   ? 1
                                   : (oc == parsers::GnssCmdOutcome::Rejected ? 0
                                                                             : 2);
        }
        if (ok && resp.find("+CGNSSPWR: READY!") != std::string::npos) {
          readyInAnswer = true;
        }
        flow.feedPowerOn(commandOutcome(ok, at.lastStatus()));
        break;
      }

      case parsers::GnssReadyAction::WaitReady:
      case parsers::GnssReadyAction::WaitReadyAgain: {
        bool seen = false;
        if (readyInAnswer) {
          seen = true;
          readyInAnswer = false;
        } else {
          uint32_t wait = plan.readyWaitMs;
          if (wait > remaining()) {
            wait = remaining();
          }
          if (wait > 0) {
            std::string line;
            seen = at.waitForLine(wait, "+CGNSSPWR: READY!", line);
          }
        }
        if (seen) {
          out.readyUrcSeen = true;
        }
        flow.feedReadyWait(seen);
        break;
      }

      case parsers::GnssReadyAction::ProbeFixQueries: {
        std::string r1;
        const bool ok1 =
            at.send("AT+CGPSINFO", r1, plan.probeTimeoutMs, plan.retries);
        const at::Status s1 = at.lastStatus();
        bool wf1 = false;
        if (ok1) {
          parsers::GnssFix f;
          wf1 = parsers::parseCgpsInfo(r1, f) != parsers::GnssResult::Missing;
        }
        if (at.desynchronized()) {
          break;  // outer loop attempts a bounded resync, then re-runs the probe
        }
        std::string r2;
        const bool ok2 =
            at.send("AT+CGNSSINFO", r2, plan.probeTimeoutMs, plan.retries);
        const at::Status s2 = at.lastStatus();
        const bool wf2 = ok2 && parsers::parseCgnssInfo(r2).present;
        if (at.desynchronized()) {
          break;  // outer loop attempts a bounded resync, then re-runs the probe
        }
        const parsers::GnssProbeOutcome oc1 = probeOutcome(ok1, s1, wf1);
        const parsers::GnssProbeOutcome oc2 = probeOutcome(ok2, s2, wf2);
        if (oc1 == parsers::GnssProbeOutcome::Answered ||
            oc2 == parsers::GnssProbeOutcome::Answered) {
          out.probeAnswered = true;
        }
        out.probeCgpsOutcome = probeOutcomeRank(oc1);
        out.probeCgnssOutcome = probeOutcomeRank(oc2);
        flow.feedProbe(oc1, oc2);
        break;
      }

      case parsers::GnssReadyAction::SendPowerOff: {
        // The ONE controlled power-cycle is COMMITTED here (counts even if the
        // channel then desyncs), so it can never run twice in one run().
        out.recoveryUsed = true;
        std::string resp;
        const bool ok =
            at.send("AT+CGNSSPWR=0", resp, plan.commandTimeoutMs, plan.retries);
        if (at.desynchronized()) {
          break;  // bounded resync; do not feed a lost-sync result
        }
        flow.feedPowerOff(commandOutcome(ok, at.lastStatus()));
        break;
      }

      case parsers::GnssReadyAction::Done:
      case parsers::GnssReadyAction::GiveUp:
        break;
    }
  }

  out.engineReady =
      flow.finished() && flow.result() == parsers::GnssReadyResult::Ready;
  if (at.desynchronized()) {
    if (!recover()) {
      out.desynced = true;
      out.reason =
          "channel could not be re-verified during the GNSS readiness flow";
      return;
    }
  }

  // Readiness SUMMARY (coordinate-free): why the engine was / was not called ready.
  if (out.engineReady) {
    out.readinessText = out.readyUrcSeen ? "ready (READY URC)"
                                         : "ready (well-formed fix probe)";
  } else {
    out.readinessText =
        std::string("NOT ready (initialPower=") +
        powerRankText(out.initialPowerState) +
        ", powerOnSent=" + (out.powerOnSent ? "yes" : "no") +
        ", powerOnAccepted=" + (out.powerOnOutcome == 1 ? "yes" : "no") +
        ", readyUrc=" + (out.readyUrcSeen ? "yes" : "no") +
        ", cgps=" + probeRankText(out.probeCgpsOutcome) +
        ", cgnss=" + probeRankText(out.probeCgnssOutcome) +
        ", recoveryUsed=" + (out.recoveryUsed ? "yes" : "no") + ")";
  }

  // GATE (proven flow defect): without a VERIFIED readiness the modem rejects the
  // position queries with a terminal ERROR on every attempt. Do NOT hammer the
  // same command for the whole (<=10 min) budget; report honestly and let the
  // caller re-prepare the engine with a bounded backoff. A terminal ERROR is NOT
  // a lost-sync condition.
  if (!out.engineReady) {
    reportStage(onStage, ctx, ("GNSS readiness " + out.readinessText).c_str());
    out.reason =
        "GNSS readiness could NOT be verified (" + out.readinessText +
        "); the bounded AT+CGPSINFO poll is skipped and the engine will be "
        "prepared again on the next attempt";
    return;
  }
  }

  // --- 3) Bounded poll of AT+CGPSINFO for a VALID UTC date/time ------------
  reportStage(onStage, ctx, "poll AT+CGPSINFO for UTC time");
  out.polls = 0;
  out.lastSamplesWanted = plan.qualitySampleGoal;
  // Defensive: the caller can never index past the bounded array, whatever it
  // passes in Plan::maxQualitySamples.
  const uint8_t sampleCap = plan.maxQualitySamples > kMaxQualitySamples
                                ? kMaxQualitySamples
                                : plan.maxQualitySamples;
  uint32_t nextStatusAtMs = plan.statusIntervalMs;
  uint32_t errStreak = 0;
  // OPT-IN no-fix cross-check pacing (see Plan::noFixCgnssProbe).
  uint32_t lastNoFixProbeMs = 0;
  bool     noFixProbeRan = false;

  // ONE short, coordinate-free status line (never a raw answer or a position).
  const auto emitWaitStatus = [&](const char* why) {
    const uint32_t elapsedS = static_cast<uint32_t>(now() - start) / 1000u;
    std::string line = std::string("AT+CGPSINFO wait: ") + why;
    line += " elapsed=" + std::to_string(elapsedS) + "s";
    line += " polls=" + std::to_string(out.polls);
    line += " nofix=" + std::to_string(out.wellFormedNoFix);
    line += " malformed=" + std::to_string(out.malformedFixes);
    line += " missing=" + std::to_string(out.missingLines);
    line += " timeout=" + std::to_string(out.pollTimeouts);
    line += " error=" + std::to_string(out.pollErrors);
    line += " overflow=" + std::to_string(out.pollOverflows);
    line += " busy=" + std::to_string(out.pollBusy);
    line += " invalidUtc=" + std::to_string(out.invalidUtcFixes);
    line += " resyncs=" + std::to_string(out.resyncs);
    line += " samples=" + std::to_string(out.sampleCount) + "/" +
            std::to_string(plan.qualitySampleGoal);
    line += " dupTime=" + std::to_string(out.duplicateTimeSkipped);
    line += " unmatched=" + std::to_string(out.unmatchedRejected);
    line += " lastPollMs=" + std::to_string(out.lastPollMs);
    line += " last=" + (out.lastPollOutcome.empty() ? std::string("none")
                                                   : out.lastPollOutcome);
    reportStage(onStage, ctx, line.c_str());
    ++out.statusReports;
  };

  while (!expired()) {
    // FIX (proven defect): NEVER start a poll with a TRUNCATED timeout. The
    // remaining budget must fit a FULL-length command timeout; otherwise the poll
    // would run with a near-zero timeout, which cannot succeed and would latch a
    // SPURIOUS desync (needlessly consuming the bounded resync budget). A
    // genuine full-timeout failure still latches exactly as before; only the
    // pathological truncated poll is removed. End the search cleanly instead.
    if (remaining() < plan.commandTimeoutMs) {
      break;
    }

    std::string resp;
    ++out.polls;
    const uint32_t pollStart = now();
    const bool ok = at.send("AT+CGPSINFO", resp, plan.commandTimeoutMs, 0);
    out.lastPollMs = static_cast<uint32_t>(now() - pollStart);

    if (!ok) {
      // Categorise the failure from the client's STATUS: NO raw answer is kept.
      switch (at.lastStatus()) {
        case at::Status::ModemError:
          ++out.pollErrors;
          out.lastPollOutcome = "ERROR";
          break;
        case at::Status::LineOverflow:
        case at::Status::ResponseOverflow:
          ++out.pollOverflows;
          out.lastPollOutcome = "overflow";
          break;
        case at::Status::BusyLine:
          ++out.pollBusy;
          out.lastPollOutcome = "busy-line";
          break;
        case at::Status::Timeout:
        case at::Status::Desynchronized:
          ++out.pollTimeouts;
          out.lastPollOutcome = "timeout";
          break;
        default:
          ++out.pollErrors;
          out.lastPollOutcome = "error";
          break;
      }
      // Bound a terminal-ERROR STORM: when the engine is not ready the modem
      // rejects AT+CGPSINFO every time. Stop early instead of hammering the same
      // command for the whole budget. A terminal ERROR alone is NEVER a desync.
      if (at.lastStatus() == at::Status::ModemError) {
        // A terminal ERROR means the cached readiness can no longer be trusted:
        // the caller must re-run the full readiness flow on the next attempt.
        out.readinessInvalid = true;
        ++errStreak;
        if (errStreak > out.maxErrorStreak) {
          out.maxErrorStreak = errStreak;
        }
        if (errStreak >= plan.maxConsecutivePollErrors) {
          out.errorStorm = true;
          reportStage(onStage, ctx,
                      "AT+CGPSINFO: repeated terminal ERROR -- bounded poll stops early");
          out.reason =
              "AT+CGPSINFO returned a terminal ERROR " +
              std::to_string(errStreak) +
              " times in a row; the bounded poll stopped early (the GNSS engine "
              "does not accept the query)";
          return;
        }
      } else {
        errStreak = 0;
      }
      // Make every abnormal poll visible at once (bounded, coordinate-free).
      reportStage(onStage, ctx,
                  ("AT+CGPSINFO poll " + out.lastPollOutcome + " after " +
                   std::to_string(out.lastPollMs) + " ms")
                      .c_str());

      if (at.desynchronized()) {
        // A single slow/delayed poll answer is a COMMON, transient condition
        // while the module is busy with the GNSS engine. Do NOT turn it into a
        // permanent stop: attempt a BOUNDED, safe resync and, if the link is
        // re-verified, keep searching (the GNSS engine is left ON).
        if (recover()) {
          continue;
        }
        out.desynced = true;
        out.reason =
            "channel could not be re-verified after an AT+CGPSINFO poll timeout "
            "(bounded resync failed)";
        return;
      }
    } else {
      errStreak = 0;  // a well-formed answer resets the ERROR streak
      parsers::GnssFix fix;
      const parsers::GnssResult parsed = parsers::parseCgpsInfo(resp, fix);
      if (parsed == parsers::GnssResult::Ok) {
        uint32_t epoch = 0;
        if (gnssUtcToEpoch(fix.utcDate, fix.utcTime, epoch)) {
          // --- Position-quality gate (official AT+CGNSSINFO, §24.2.12) -------
          // A coordinate is only handed to the caller (and may only build/move
          // an anchor) when it passes the initial quality gate. A rejected fix
          // produces NO position and changes NO anchor; only QUALITY-REJECTED is
          // reported (coordinate-free).
          std::string qresp;
          const bool qok =
              at.send("AT+CGNSSINFO", qresp, plan.commandTimeoutMs, 0);
          if (at.desynchronized()) {
            if (recover()) {
              continue;
            }
            out.desynced = true;
            out.reason =
                "channel could not be re-verified after an AT+CGNSSINFO query";
            return;
          }
          // The POSITION and the QUALITY must come from the SAME answer. With the
          // quality gate active the matched position is REQUIRED; with the gate
          // disabled (host tests of the older behaviour) there is no quality to
          // pair, so the AT+CGPSINFO position is used as before.
          const bool keepMatchedPosition = plan.qualityGateEnabled;
          parsers::CgnssInfo qi;
          if (qok) {
            qi = parsers::parseCgnssInfo(qresp, keepMatchedPosition);
          }
          out.lastFixMode = qi.fixMode;
          out.lastSats = qi.satsUsed;
          out.lastPdop = qi.dopParsed ? qi.pdop : -1.0;
          out.lastHdop = qi.dopParsed ? qi.hdop : -1.0;

          // ONE authoritative quality decision (track_policy classifier). There is
          // NO second, contradicting gate: the STRICT default reproduces the old
          // hard gate exactly, and the FAIR tier is consulted ONLY when opted in.
          trackpolicy::QualityThresholds qth;
          qth.minFixMode = plan.qualityMinFixMode;
          qth.minSats = plan.qualityMinSats;
          qth.goodMaxHdop = plan.qualityMaxHdop;
          qth.goodMaxPdop = plan.qualityMaxPdop;
          qth.fairMaxHdop = plan.qualityFairMaxHdop;
          qth.fairMaxPdop = plan.qualityFairMaxPdop;
          qth.allowFair = plan.qualityAllowFair;
          // PARSE / FIELD VALIDITY is evaluated BEFORE the thresholds (see
          // track_policy.h): an UNKNOWN field is never a measured value, so an
          // unrecognised layout, a missing DOP trio and a MEASURED 2D fix are three
          // DIFFERENT outcomes -- an unknown fix mode is NEVER reported as a
          // measured 2D fix. `countsParsed` (mode + satellites) is kept APART from
          // `qualityParsed` (which also needs the DOP trio). The DECISION is
          // unchanged: every parse-failure case is still Rejected.
          const double mHdop = qi.dopParsed ? qi.hdop : -1.0;
          const double mPdop = qi.dopParsed ? qi.pdop : -1.0;
          trackpolicy::QualityReason qr = trackpolicy::QualityReason::None;
          const trackpolicy::QualityClass qcls =
              plan.qualityGateEnabled
                  ? trackpolicy::classifyMeasurementWithReason(
                        qi.present, qi.countsParsed, qi.dopParsed, qi.fixMode,
                        qi.satsUsed, mHdop, mPdop, qth, qr)
                  : trackpolicy::QualityClass::Good;
          // Carry the LAST parsed measurement's diagnostics to the caller so a
          // rejection can be explained later WITHOUT any coordinate, raw answer or
          // secret. Each field keeps its OWN validity: the mode and the satellite
          // total SURVIVE even when only the DOP trio was missing.
          out.lastMeas.attempted = true;
          out.lastMeas.parseStatus =
              !qi.present ? 1u : (qi.countsParsed ? 0u : 2u);
          out.lastMeas.fixModeValid = qi.countsParsed;
          out.lastMeas.fixMode = qi.countsParsed ? qi.fixMode : -1;
          out.lastMeas.satsValid = qi.countsParsed;
          out.lastMeas.sats = qi.countsParsed ? qi.satsUsed : -1;
          out.lastMeas.hdopValid = qi.dopParsed;
          out.lastMeas.hdop = mHdop;
          out.lastMeas.pdopValid = qi.dopParsed;
          out.lastMeas.pdop = mPdop;
          out.lastMeas.dopStatus = qi.dopStatus;
          out.lastMeas.reason = static_cast<uint8_t>(qr);
          // The MEASUREMENT time of THIS answer is SEPARATE from the accepted-fix
          // time and the event time: kept ONLY when THIS answer validated its own
          // UTC -- never inferred from another result.
          out.lastMeas.measTimeValid = false;
          out.lastMeas.measEpoch = 0;
          if (qi.timePresent) {
            uint32_t me = 0;
            if (gnssUtcToEpoch(qi.utcDate, qi.utcTime, me)) {
              out.lastMeas.measTimeValid = true;
              out.lastMeas.measEpoch = me;
            }
          }
          const bool qualityOk = !plan.qualityGateEnabled ||
                                 trackpolicy::qualityAccept(qcls, qth);
          std::string qreason;
          if (!plan.qualityGateEnabled) {
            qreason = "quality accepted (gate disabled)";
          } else if (qualityOk) {
            qreason = (qcls == trackpolicy::QualityClass::Fair)
                          ? "quality accepted (FAIR, experimental)"
                          : "quality accepted";
          } else {
            // Cosmetic ONLY: reuse the documented GOOD-gate rejection text so the
            // logged reason is unchanged (the DECISION is the classifier above).
            (void)parsers::cgnssQualityAccepted(
                qi, plan.qualityMinFixMode, plan.qualityMinSats,
                plan.qualityMaxHdop, plan.qualityMaxPdop, qreason);
          }
          if (!qualityOk) {
            ++out.qualityRejected;
            out.lastQualityReason = qreason;
            out.lastPollOutcome = "quality-rejected";
            char ql[160];
            std::snprintf(ql, sizeof(ql),
                          "quality rejected: fix=%d sats=%d pdop=%.1f hdop=%.1f (%s)",
                          qi.fixMode, qi.satsUsed,
                          qi.dopParsed ? qi.pdop : -1.0,
                          qi.dopParsed ? qi.hdop : -1.0, qreason.c_str());
            reportStage(onStage, ctx, ql);
            // Bounded, coordinate-free DIAGNOSTIC (first THREE failures only):
            // reveals the EXACT stage (command result / line / payload SHAPE /
            // where parsing stopped) WITHOUT any raw line, coordinate or date.
            if (out.qualityRejected <= 3) {
              const char* sendTxt =
                  qok ? "OK" : at::statusText(at.lastStatus());
              char d[240];
              if (qi.diag == "no-quartet") {
                // Marker-only candidate + the EXACT coordinate rule that failed
                // (digit counts only; never a value / raw line).
                std::snprintf(
                    d, sizeof(d),
                    "quality diag: qsend=%s line=%s fields=%d q=%d cand=%d "
                    "coord=%s",
                    sendTxt, qi.present ? "yes" : "no", qi.fieldCount,
                    qi.quartetIndex, qi.candidateIndex,
                    qi.coordDiag.empty() ? "n/a" : qi.coordDiag.c_str());
              } else {
                std::snprintf(
                    d, sizeof(d),
                    "quality diag: qsend=%s line=%s fields=%d q=%d diag=%s",
                    sendTxt, qi.present ? "yes" : "no", qi.fieldCount,
                    qi.quartetIndex, qi.diag.empty() ? "ok" : qi.diag.c_str());
              }
              reportStage(onStage, ctx, d);
            }
            // Keep searching for a QUALITY fix (no anchor/position change here).
          } else {
            // --- A QUALITY fix. Now decide whether it may be USED -------------
            // Position, QUALITY and TIME must all come from the SAME answer:
            //   * a coordinate certified by the quality of a DIFFERENT command is
            //     never used (it would claim a quality check that never happened);
            //   * the TIME of a different command is never substituted either, so
            //     an answer with a MISSING or INVALID date/time cannot become a
            //     sample at all. Deduplication and the freshness check therefore
            //     always run over the VERIFIED time of ONE measurement.
            // (The AT+CGPSINFO time survives only as the LEGACY fallback for a
            // caller that switched the quality gate off, where no matched
            // measurement exists in the first place.)
            uint32_t sampleEpoch = epoch;  // legacy: gate disabled, no match
            bool timeFromCgnss = false;
            bool usable = true;
            const char* rejectWhat = nullptr;

            if (keepMatchedPosition) {
              uint32_t cgnssEpoch = 0;
              if (!qi.coordinateValid) {
                usable = false;
                rejectWhat = "the same answer carried NO validated position";
              } else if (!qi.timePresent) {
                usable = false;
                rejectWhat = "the same answer carried NO date/time";
              } else if (!gnssUtcToEpoch(qi.utcDate, qi.utcTime, cgnssEpoch)) {
                usable = false;
                rejectWhat = "the reported date/time is INVALID";
              } else {
                sampleEpoch = cgnssEpoch;  // verified time OF THIS measurement
                timeFromCgnss = true;
              }
            }

            bool duplicateTime = false;
            if (usable) {
              for (uint8_t i = 0; i < out.sampleCount; ++i) {
                if (out.samples[i].epoch == sampleEpoch) {
                  duplicateTime = true;
                  break;
                }
              }
            }

            bool acceptedNow = false;
            if (!usable) {
              ++out.unmatchedRejected;
              out.lastQualityReason = "unmatched";
              out.lastPollOutcome = "quality-unmatched";
              reportStage(onStage, ctx,
                          (std::string("quality unmatched: ") + rejectWhat +
                           "; the fix is NOT used and NOT counted")
                              .c_str());
            } else if (duplicateTime) {
              // A re-read of one measurement is NOT new evidence: it may not be
              // counted twice, or a single fix could masquerade as a cluster.
              ++out.duplicateTimeSkipped;
              out.lastQualityReason = "duplicate-time";
              out.lastPollOutcome = "quality-duplicate";
              reportStage(onStage, ctx,
                          "quality sample skipped: the SAME GNSS time was already "
                          "counted (one fix is never counted twice)");
            } else {
              const double useLat =
                  keepMatchedPosition ? qi.latitude : fix.latitude;
              const double useLon =
                  keepMatchedPosition ? qi.longitude : fix.longitude;
              if (out.sampleCount < sampleCap) {
                QualitySample& qs = out.samples[out.sampleCount];
                qs.latitude = useLat;
                qs.longitude = useLon;
                qs.epoch = sampleEpoch;
                qs.hdop = qi.dopParsed ? qi.hdop : 0.0;
                qs.pdop = qi.dopParsed ? qi.pdop : 0.0;
                qs.fixMode = qi.fixMode;
                qs.satsUsed = qi.satsUsed;
                qs.timeFromCgnss = timeFromCgnss;
                qs.qualityClass = qcls;
                ++out.sampleCount;
                if (qs.hdop > 0.0) {
                  if (out.sampleHdopMin < 0.0 || qs.hdop < out.sampleHdopMin) {
                    out.sampleHdopMin = qs.hdop;
                  }
                  if (qs.hdop > out.sampleHdopMax) {
                    out.sampleHdopMax = qs.hdop;
                  }
                }
              }
              ++out.qualityAcceptedCount;
              if (qcls == trackpolicy::QualityClass::Fair) {
                ++out.fairAcceptedCount;
              } else {
                ++out.goodAcceptedCount;
              }
              acceptedNow = true;
              out.lastQualityReason = "accepted";
              out.timeFound = true;
              out.utcDate = timeFromCgnss ? qi.utcDate : fix.utcDate;
              out.utcTime = timeFromCgnss ? qi.utcTime : fix.utcTime;
              out.epochUtc = sampleEpoch;
              out.lastPollOutcome = "fix";
              if (plan.captureFix) {
                // OPT-IN: copy the MATCHED position AND its own optional metric
                // fields out ONLY when the caller explicitly asked for it. Every
                // field comes from THIS ONE answer (the +CGNSSINFO measurement the
                // position itself came from): the speed/course/altitude of a
                // DIFFERENT command are NEVER substituted, because that would pair
                // two different measurements. A field the answer did not carry
                // stays INVALID, so the caller can fall back to a
                // coordinate-derived speed instead of a foreign one. Never logged.
                out.fix.valid = true;
                out.fix.latitude = useLat;
                out.fix.longitude = useLon;
                if (timeFromCgnss) {
                  out.fix.speedValid = qi.speedValid;
                  out.fix.speedKmh = qi.speedKmh;
                  out.fix.courseValid = qi.courseValid;
                  out.fix.courseDeg = qi.courseDeg;
                  out.fix.altitudeValid = qi.altitudeValid;
                  out.fix.altitudeM = qi.altitudeM;
                } else {
                  // LEGACY path only (quality gate disabled: no matched answer
                  // exists, so the +CGPSINFO measurement IS the measurement).
                  out.fix.speedValid = fix.speedValid;
                  out.fix.speedKmh = fix.speedKmh;
                  out.fix.courseValid = fix.courseValid;
                  out.fix.courseDeg = fix.courseDeg;
                  out.fix.altitudeValid = fix.altitudeValid;
                  out.fix.altitudeM = fix.altitude;
                }
              }
              // Coordinate-free progress: how many DISTINCT quality samples the
              // caller has, and what quality they carried.
              char sl[176];
              std::snprintf(
                  sl, sizeof(sl),
                  "quality sample %u/%d accepted: fix=%d sats=%d hdop=%.1f "
                  "time=%s",
                  static_cast<unsigned>(out.sampleCount),
                  static_cast<int>(plan.qualitySampleGoal), qi.fixMode,
                  qi.satsUsed, qi.dopParsed ? qi.hdop : -1.0,
                  timeFromCgnss ? "cgnssinfo" : "cgpsinfo");
              reportStage(onStage, ctx, sl);
            }

            // Stop only when the goal is reached; every rejection above simply
            // falls through to the bounded, delayed next poll.
            if (acceptedNow &&
                (plan.qualitySampleGoal <= 1 ||
                 out.sampleCount >= plan.qualitySampleGoal)) {
              break;
            }
            if (acceptedNow && plan.sampleSpacingMs > 0 && !expired()) {
              const uint32_t afterSample = remaining();
              if (afterSample == 0) {
                break;
              }
              delay(plan.sampleSpacingMs < afterSample ? plan.sampleSpacingMs
                                                       : afterSample);
            }
          }
        } else {
          // A valid COORDINATE fix whose UTC could not be validated.
          ++out.invalidUtcFixes;
          out.lastPollOutcome = "valid-fix-invalid-utc";
          reportStage(onStage, ctx,
                      "AT+CGPSINFO: valid fix but INVALID UTC date/time");
        }
      } else if (parsed == parsers::GnssResult::NoFix) {
        ++out.wellFormedNoFix;
        out.lastPollOutcome = "no-fix";
        // OPT-IN cross-check (DIAGNOSTIC ONLY): +CGPSINFO answers "no fix" -- does
        // the SEPARATE +CGNSSINFO command see one? Bounded and rate limited; the
        // answer is ONLY summarised (no coordinate / no time / no quality is ever
        // used, and the position/time/quality/send paths are untouched).
        const bool probeDue =
            !noFixProbeRan ||
            (now() - lastNoFixProbeMs) >= plan.noFixCgnssProbeIntervalMs;
        if (plan.noFixCgnssProbe && !out.desynced &&
            out.noFixCgnssProbes < plan.maxNoFixCgnssProbes && probeDue) {
          std::string cresp;
          const bool cok = at.send("AT+CGNSSINFO", cresp, plan.commandTimeoutMs, 0);
          lastNoFixProbeMs = now();
          noFixProbeRan = true;
          if (at.desynchronized()) {
            if (recover()) {
              continue;
            }
            out.desynced = true;
            out.reason =
                "channel could not be re-verified after a no-fix AT+CGNSSINFO probe";
            return;
          }
          ++out.noFixCgnssProbes;
          parsers::CgnssInfo ci;
          if (cok) {
            ci = parsers::parseCgnssInfo(cresp, /*keepFix=*/false);
          }
          out.lastNoFixCgnssFixMode = ci.fixMode;
          out.lastNoFixCgnssSats = ci.satsUsed;
          out.lastNoFixCgnssPdop = ci.dopParsed ? ci.pdop : -1.0;
          out.lastNoFixCgnssHdop = ci.dopParsed ? ci.hdop : -1.0;
          if (ci.fix) {
            ++out.noFixCgnssWithFix;
          }
          char cl[224];
          std::snprintf(
              cl, sizeof(cl),
              "cgnss no-fix cross-check: cgps=no-fix cgnssSend=%s line=%s "
              "allEmpty=%s fix=%s fixMode=%d sats=%d pdop=%.1f hdop=%.1f",
              cok ? "OK" : at::statusText(at.lastStatus()),
              ci.present ? "yes" : "no", ci.allEmpty ? "yes" : "no",
              ci.fix ? "yes" : "no", ci.fixMode, ci.satsUsed,
              ci.dopParsed ? ci.pdop : -1.0, ci.dopParsed ? ci.hdop : -1.0);
          reportStage(onStage, ctx, cl);
        }
      } else if (parsed == parsers::GnssResult::Malformed) {
        ++out.malformedFixes;
        out.lastPollOutcome = "malformed";
        // parsers::parseCgpsInfo's reason is GUARANTEED coordinate-free.
        reportStage(onStage, ctx,
                    ("AT+CGPSINFO malformed: " + fix.reason).c_str());
      } else {
        ++out.missingLines;
        out.lastPollOutcome = "no-CGPSINFO-line";
        reportStage(onStage, ctx, "AT+CGPSINFO answer carried no +CGPSINFO line");
      }
    }

    // Periodic short status while we keep waiting (~30 s by default).
    const uint32_t elapsed = static_cast<uint32_t>(now() - start);
    if (elapsed >= nextStatusAtMs) {
      emitWaitStatus("still waiting");
      nextStatusAtMs = elapsed + plan.statusIntervalMs;
    }

    const uint32_t after = remaining();
    if (after == 0) {
      break;
    }
    delay(plan.pollIntervalMs < after ? plan.pollIntervalMs : after);
  }

  out.waitedMs = now() - start;
  if (out.timeFound) {
    out.reason =
        "valid GNSS UTC date/time obtained (coordinates never read or logged)";
  } else if (out.engineReady) {
    out.reason =
        "the GNSS engine is ready but no VALID UTC date/time arrived within the "
        "bounded window";
  } else {
    out.reason =
        "GNSS readiness not confirmed and no valid UTC date/time within the "
        "bounded window";
  }
  // MATCHED-sample summary (coordinate-free): how many DISTINCT quality samples
  // the caller received, and how many were refused because the position and the
  // quality could not be paired or the GNSS time was a repeat.
  if (plan.qualitySampleGoal > 1) {
    out.reason += "; matched quality samples=" +
                  std::to_string(out.sampleCount) + "/" +
                  std::to_string(plan.qualitySampleGoal) +
                  " (dupTime=" + std::to_string(out.duplicateTimeSkipped) +
                  ", unmatched=" + std::to_string(out.unmatchedRejected) + ")";
  }
}

}  // namespace gnsstime
