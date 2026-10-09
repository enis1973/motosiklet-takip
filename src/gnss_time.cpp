#include "gnss_time.h"

#include <cstdint>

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
        flow.feedProbe(probeOutcome(ok1, s1, wf1), probeOutcome(ok2, s2, wf2));
        break;
      }

      case parsers::GnssReadyAction::SendPowerOff: {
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

  // --- 3) Bounded poll of AT+CGPSINFO for a VALID UTC date/time ------------
  reportStage(onStage, ctx, "poll AT+CGPSINFO for UTC time");
  out.polls = 0;
  while (!expired()) {
    std::string resp;
    ++out.polls;
    // Clip the per-poll timeout to the remaining budget so the search cannot run
    // meaningfully past the hard cap.
    const uint32_t left = remaining();
    const uint32_t pollTimeout =
        plan.commandTimeoutMs < left ? plan.commandTimeoutMs : left;
    const bool ok = at.send("AT+CGPSINFO", resp, pollTimeout, 0);
    if (ok) {
      parsers::GnssFix fix;
      if (parsers::parseCgpsInfo(resp, fix) == parsers::GnssResult::Ok) {
        uint32_t epoch = 0;
        if (gnssUtcToEpoch(fix.utcDate, fix.utcTime, epoch)) {
          out.timeFound = true;
          out.utcDate = fix.utcDate;  // date only by default: no coordinate copy
          out.utcTime = fix.utcTime;
          out.epochUtc = epoch;
          if (plan.captureFix) {
            // OPT-IN: copy the validated fix (and its optional measurements) out
            // ONLY when the caller explicitly asked for it. Never logged here.
            out.fix.valid = true;
            out.fix.latitude = fix.latitude;
            out.fix.longitude = fix.longitude;
            out.fix.speedValid = fix.speedValid;
            out.fix.speedKmh = fix.speedKmh;
            out.fix.courseValid = fix.courseValid;
            out.fix.courseDeg = fix.courseDeg;
            out.fix.altitudeValid = fix.altitudeValid;
            out.fix.altitudeM = fix.altitude;
          }
          break;
        }
      }
    } else if (at.desynchronized()) {
      // A single slow/delayed poll answer is a COMMON, transient condition while
      // the module is busy with the GNSS engine. Do NOT turn it into a permanent
      // stop: attempt a BOUNDED, safe resync and, if the link is re-verified,
      // keep searching (the GNSS engine is left ON).
      if (recover()) {
        continue;
      }
      out.desynced = true;
      out.reason =
          "channel could not be re-verified after an AT+CGPSINFO poll timeout "
          "(bounded resync failed)";
      return;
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
        "bounded window (<= 120 s)";
  } else {
    out.reason =
        "GNSS readiness not confirmed and no valid UTC date/time within the "
        "bounded window (<= 120 s)";
  }
}

}  // namespace gnsstime
