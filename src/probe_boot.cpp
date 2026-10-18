#include "probe_boot.h"

#include <string>

#include "parsers.h"

namespace probeboot {
namespace {

// The SAME tolerance tlsctx uses for its own post-write check
// (tls_context.cpp: kClockToleranceSec = 900 s). Kept here because tlsctx only
// computes `clockVerifiedClose` when it WROTE the clock; an ALREADY-usable clock
// is never compared to the trusted UTC there, so the probe must do it itself.
constexpr uint32_t kClockToleranceSec = 900;

void stage(StageFn fn, void* ctx, const char* text) {
  if (fn != nullptr) fn(ctx, text);
}

bool sendFixed(AtClient& at, const char* command, uint32_t timeoutMs) {
  std::string response;
  return at.send(command, response, timeoutMs, 0);
}

// Wraparound-safe: both operands come from the SAME monotonic millisecond clock.
uint32_t elapsedMs(uint32_t nowMs, uint32_t thenMs) { return nowMs - thenMs; }

// Attached + at least ONE active PDP context -- the minimum for a TLS request.
bool pdpReady(AtClient& at, uint32_t timeoutMs, std::string& why) {
  std::string attach;
  if (!at.send("AT+CGATT?", attach, timeoutMs, 0)) {
    why = "AT+CGATT? did not complete";
    return false;
  }
  if (parsers::parseCgatt(attach) != parsers::AttachState::Attached) {
    why = "the modem is NOT attached";
    return false;
  }
  std::string active;
  if (!at.send("AT+CGACT?", active, timeoutMs, 0)) {
    why = "AT+CGACT? did not complete";
    return false;
  }
  parsers::PdpActivations acts;
  bool anyActive = false;
  if (parsers::parseCgact(active, acts) && acts.present) {
    for (size_t i = 0; i < acts.items.size(); ++i) {
      if (acts.items[i].parsed && acts.items[i].state == 1) anyActive = true;
    }
  }
  if (!anyActive) {
    why = "no ACTIVE PDP context";
    return false;
  }
  return true;
}

}  // namespace

void run(AtClient& at, at::NowFn now, at::DelayFn delay, const Plan& plan,
         Result& out, StageFn onStage, void* ctx) {
  out = Result();
  const uint32_t started = now();
  auto overBudget = [&]() {
    return elapsedMs(now(), started) >= plan.budgetMs;
  };

  // --- 0) bounded AT handshake ---------------------------------------------
  stage(onStage, ctx, "probe boot: AT handshake");
  if (!sendFixed(at, "AT", plan.commandTimeoutMs)) {
    out.desynced = at.desynchronized();
    out.reason = "AT handshake failed; no request was sent";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }
  out.handshakeOk = true;
  (void)sendFixed(at, "ATE0", plan.commandTimeoutMs);

  if (overBudget()) {
    out.reason = "preparation budget exhausted after the AT handshake";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }

  // --- 1) TRUSTED GNSS UTC (no invented date) ------------------------------
  stage(onStage, ctx, "probe boot: GNSS UTC (bounded)");
  gnsstime::run(at, now, delay, plan.gnss, out.gnss, onStage, ctx);
  if (out.gnss.desynced) {
    out.desynced = true;
    out.reason = "AT channel desynchronised while acquiring GNSS UTC";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }
  if (!out.gnss.timeFound || out.gnss.epochUtc == 0) {
    out.reason = "no TRUSTED GNSS UTC within the bound (no date was invented)";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }
  out.gnssOk = true;
  out.trustedUtc = out.gnss.epochUtc;

  if (overBudget()) {
    out.reason = "preparation budget exhausted after GNSS UTC";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }

  // --- 2) verified TLS context 2, clocked from that UTC --------------------
  stage(onStage, ctx, "probe boot: TLS provisioning (context 2)");
  tlsctx::Plan tp = plan.tls;
  tp.trustedEpochUtc = out.trustedUtc;  // the ONLY clock source used
  tlsctx::runProvision(at, tp, out.tls, onStage, ctx);

  out.caReused = out.tls.caAlreadyPresent;

  // CLOCK: "usable" is NOT enough -- it must be CLOSE to the trusted GNSS UTC.
  // Closeness is required on BOTH paths; what differs is what else is required:
  //  * the clock was ALREADY usable -> tlsctx writes nothing and therefore never
  //    compares it to the trusted UTC, so closeness measured HERE is the whole
  //    gate (rewriting a correct clock is NOT required).
  //  * the clock had to be WRITTEN -> tlsctx's own chain still applies:
  //    clockWritten && clockWriteOk && clockAfterUsable && clockVerifiedClose,
  //    plus the closeness measured HERE.
  {
    uint32_t clockEpoch = 0;
    const bool alreadyUsable = out.tls.clockWasUsable;
    const bool haveEpoch =
        alreadyUsable ? tlsctx::cclkToEpoch(out.tls.clockBefore, clockEpoch)
                      : tlsctx::cclkToEpoch(out.tls.clockAfter, clockEpoch);
    if (haveEpoch) {
      out.clockDiffSec = clockEpoch > out.trustedUtc
                             ? clockEpoch - out.trustedUtc
                             : out.trustedUtc - clockEpoch;
    }
    const bool close = haveEpoch && out.clockDiffSec <= kClockToleranceSec;
    const bool writtenOk = out.tls.clockWritten && out.tls.clockWriteOk &&
                           out.tls.clockAfterUsable && out.tls.clockVerifiedClose;
    out.clockOk = !out.tls.needsTrustedTime && close &&
                  (alreadyUsable ? true : writtenOk);
  }

  out.caOk = out.tls.caAssigned && out.tls.caFileListed;
  out.contextOk = out.tls.contextVerified && out.tls.authmode == 1 &&
                  out.tls.ignorelocaltime == 0 && out.tls.enableSni == 1;

  if (out.tls.desynced) {
    out.desynced = true;
    out.reason = "AT channel desynchronised during TLS provisioning";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }
  if (!out.clockOk) {
    out.reason =
        "the modem clock is NOT verified CLOSE to the trusted GNSS UTC "
        "(measured difference " + std::to_string(out.clockDiffSec) +
        " s, allowed " + std::to_string(kClockToleranceSec) + " s)";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }
  if (!out.caOk) {
    out.reason = "the CA is not assigned/listed for the verified context";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }
  if (!out.contextOk) {
    out.reason =
        "TLS context is NOT verified (TLS1.2 / authmode=1 / SNI=1 / "
        "ignorelocaltime=0)";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }

  if (overBudget()) {
    out.reason = "preparation budget exhausted after TLS provisioning";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }

  // --- 3) packet-data preconditions ---------------------------------------
  stage(onStage, ctx, "probe boot: packet-data preconditions");
  std::string why;
  if (!pdpReady(at, plan.commandTimeoutMs, why)) {
    out.desynced = at.desynchronized();
    out.reason = "packet-data preconditions not verified: " + why;
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }
  out.pdpOk = true;

  if (overBudget()) {
    out.reason = "preparation budget exhausted before the probe sequence";
    out.elapsedMs = elapsedMs(now(), started);
    return;
  }

  // --- 4) THE ONLY PLACE a USERDATA header / HTTPACTION can be issued ------
  stage(onStage, ctx, "probe boot: R0..R3 (synthetic headers only)");
  userdataprobe::run(at, plan.probe, out.probe, onStage, ctx);
  out.probeRan = true;
  out.state = Result::State::ProbeRan;
  out.elapsedMs = elapsedMs(now(), started);
}

}  // namespace probeboot
