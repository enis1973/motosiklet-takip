#include "net_recovery.h"

#include <cstdio>
#include <string>

#include "parsers.h"

// ---------------------------------------------------------------------------
// Bounded packet-data recovery (see net_recovery.h for the full rationale).
//
// Design rules enforced here:
//   * ONE exchange at a time; every AT command is bounded by the caller's
//     command timeout, and the whole round is bounded by Plan::maxRoundMs;
//   * a state that could not be MEASURED is reported as UNKNOWN, never as
//     "detached"/"not registered" (no verdict is invented);
//   * the packet domain is re-attached with AT+CGATT=1 (a standard 3GPP command
//     that involves no APN) and the EXISTING context is activated with
//     AT+CGACT=1,<cid>;
//   * the APN is NEVER written unless the caller explicitly opted in (an APN
//     supplied AND Plan::allowPdpDefine). A missing context is reported instead;
//   * NO modem reset / power cycle is ever performed here;
//   * the moment the AT channel reports a desync, the round stops and nothing
//     further is transmitted (the AtClient latch refuses later commands anyway).
// ---------------------------------------------------------------------------

namespace netrecovery {

const char* stageText(Stage s) {
  switch (s) {
    case Stage::None:
      return "none";
    case Stage::Sim:
      return "SIM";
    case Stage::Registration:
      return "registration";
    case Stage::Attach:
      return "attach";
    case Stage::Pdp:
      return "PDP";
  }
  return "unknown";
}

const char* outcomeText(Outcome o) {
  switch (o) {
    case Outcome::NotAttempted:
      return "NOT_ATTEMPTED";
    case Outcome::Ready:
      return "READY";
    case Outcome::SimNotReady:
      return "SIM_NOT_READY";
    case Outcome::NotRegistered:
      return "NOT_REGISTERED";
    case Outcome::AttachFailed:
      return "ATTACH_FAILED";
    case Outcome::NoPdpDefined:
      return "NO_PDP_DEFINED";
    case Outcome::ActivationFailed:
      return "ACTIVATION_FAILED";
    case Outcome::CommandRejected:
      return "COMMAND_REJECTED";
    case Outcome::BoundedRound:
      return "BOUNDED_ROUND";
    case Outcome::Desynced:
      return "DESYNCED";
  }
  return "UNKNOWN";
}

Result run(AtClient& at, at::NowFn now, at::DelayFn delay, const Plan& plan,
           StageFn onStage, void* ctx) {
  Result r;
  const uint32_t start = now();

  const auto say = [&](const char* text) {
    if (onStage != nullptr) {
      onStage(ctx, text);
    }
  };
  const auto elapsed = [&]() -> uint32_t { return now() - start; };
  const auto withinRound = [&]() -> bool {
    return elapsed() < plan.maxRoundMs;
  };
  // A latched channel ends the round at once: no command is ever transmitted on
  // a desynchronised link.
  const auto latched = [&]() -> bool {
    if (at.desynchronized()) {
      r.desynced = true;
      r.outcome = Outcome::Desynced;
      r.reason =
          "AT channel desynchronised during the network round; nothing further "
          "was transmitted";
      r.elapsedMs = elapsed();
      return true;
    }
    return false;
  };
  const auto boundedOut = [&]() {
    r.outcome = Outcome::BoundedRound;
    r.reason = "the bounded network round reached its hard time cap";
    r.elapsedMs = elapsed();
  };

  if (latched()) {
    return r;
  }

  // --- 1) SIM: is the card readable and READY? -------------------------------
  r.failedStage = Stage::Sim;
  say("network: check SIM (AT+CPIN?)");
  {
    std::string resp;
    const bool ok = at.send("AT+CPIN?", resp, plan.commandTimeoutMs, plan.retries);
    if (latched()) {
      return r;
    }
    if (!ok) {
      r.outcome = Outcome::CommandRejected;
      r.reason =
          "the SIM state could not be MEASURED (AT+CPIN? was not answered with "
          "OK) -- this is NOT reported as 'no SIM'";
      r.elapsedMs = elapsed();
      return r;
    }
    r.simReady = resp.find("READY") != std::string::npos;
    if (!r.simReady) {
      const bool line = resp.find("+CPIN:") != std::string::npos;
      r.outcome = Outcome::SimNotReady;
      r.reason =
          line ? "the SIM is present but NOT ready (a PIN/PUK may be required)"
               : "AT+CPIN? answered without a +CPIN: line -> the SIM state is "
                 "UNKNOWN";
      r.elapsedMs = elapsed();
      return r;
    }
  }

  // --- 2) REGISTRATION -------------------------------------------------------
  r.failedStage = Stage::Registration;
  say("network: check registration (AT+CREG?/AT+CEREG?)");
  {
    static const char* kTokens[2] = {"+CREG:", "+CEREG:"};
    static const char* kCmds[2] = {"AT+CREG?", "AT+CEREG?"};
    bool known = false;
    bool registered = false;
    for (int i = 0; i < 2; ++i) {
      if (!withinRound()) {
        boundedOut();
        return r;
      }
      std::string resp;
      const bool ok = at.send(kCmds[i], resp, plan.commandTimeoutMs, plan.retries);
      if (latched()) {
        return r;
      }
      if (!ok) {
        continue;  // a rejected query is NOT evidence of "not registered"
      }
      parsers::Registration p;
      if (parsers::parseRegistration(resp, kTokens[i], p) && p.present &&
          p.parsed) {
        known = true;
        if (p.registered()) {
          registered = true;
          break;
        }
      }
    }
    r.registrationKnown = known;
    r.registered = registered;
    if (known && !registered) {
      r.outcome = Outcome::NotRegistered;
      r.reason =
          "the modem reports that it is NOT registered (clear evidence from "
          "AT+CREG?/AT+CEREG?)";
      r.elapsedMs = elapsed();
      return r;
    }
    if (!known) {
      say("network: registration could not be measured; the attach check "
          "continues");
    }
  }

  // --- 3) ATTACH (AT+CGATT? / bounded AT+CGATT=1) ----------------------------
  r.failedStage = Stage::Attach;
  say("network: check the packet-domain attach state (AT+CGATT?)");
  {
    bool measured = false;
    const auto queryAttached = [&]() {
      measured = false;
      std::string resp;
      if (!at.send("AT+CGATT?", resp, plan.commandTimeoutMs, plan.retries)) {
        return;
      }
      const parsers::AttachState s = parsers::parseCgatt(resp);
      if (s == parsers::AttachState::Attached) {
        r.attached = true;
        measured = true;
      } else if (s == parsers::AttachState::Detached) {
        r.attached = false;
        measured = true;
      }  // Unknown stays UNKNOWN -- it is never rounded to "detached"
    };

    queryAttached();
    if (latched()) {
      return r;
    }
    if (!r.attached) {
      for (uint8_t t = 0; t < plan.maxAttachTries && !r.attached; ++t) {
        if (!withinRound()) {
          boundedOut();
          return r;
        }
        std::string resp;
        say("network: re-attach to the packet domain (AT+CGATT=1)");
        ++r.attachTries;
        (void)at.send("AT+CGATT=1", resp, plan.commandTimeoutMs, plan.retries);
        if (latched()) {
          return r;
        }
        if (plan.pauseMs > 0) {
          delay(plan.pauseMs);
        }
        if (!withinRound()) {
          break;
        }
        queryAttached();
        if (latched()) {
          return r;
        }
      }
      if (!r.attached) {
        r.outcome = Outcome::AttachFailed;
        r.reason =
            measured
                ? "the packet domain is NOT attached and the bounded "
                  "AT+CGATT=1 attempts did not attach it"
                : "the attach state could not be MEASURED (AT+CGATT? answered "
                  "neither 0 nor 1)";
        r.elapsedMs = elapsed();
        return r;
      }
    }
  }

  // --- 4) PDP: an EXISTING context (APN present) must be ACTIVE --------------
  r.failedStage = Stage::Pdp;
  say("network: check the PDP context (AT+CGDCONT?/AT+CGACT?)");
  {
    std::string resp;
    const bool cgdcontOk =
        at.send("AT+CGDCONT?", resp, plan.commandTimeoutMs, plan.retries);
    if (latched()) {
      return r;
    }
    if (cgdcontOk) {
      parsers::PdpContexts ctxs;
      if (parsers::parseCgdcont(resp, ctxs)) {
        int chosen = -1;
        for (const parsers::PdpContext& c : ctxs.items) {
          if (!c.apnPresent) {
            continue;  // the APN VALUE is never read out; only its presence
          }
          r.apnDefined = true;
          if (c.cid == 1) {
            chosen = 1;
            break;
          }
          if (chosen < 0) {
            chosen = c.cid;
          }
        }
        if (chosen >= 0) {
          r.cid = chosen;
        }
      }
    } else {
      say("network: the PDP context list could not be read (AT+CGDCONT? was not "
          "answered)");
    }

    const auto queryActive = [&]() {
      std::string resp2;
      if (!at.send("AT+CGACT?", resp2, plan.commandTimeoutMs, plan.retries)) {
        return;
      }
      parsers::PdpActivations acts;
      if (!parsers::parseCgact(resp2, acts)) {
        return;
      }
      if (r.cid >= 0) {
        // A context is known: only THAT context's state is accepted.
        for (const parsers::PdpActivation& a : acts.items) {
          if (a.cid == r.cid) {
            r.pdpActive = (a.state == 1);
            return;
          }
        }
        r.pdpActive = false;
        return;
      }
      // No context was readable: accept ANY active one and adopt its id.
      for (const parsers::PdpActivation& a : acts.items) {
        if (a.state == 1) {
          r.cid = a.cid;
          r.pdpActive = true;
          return;
        }
      }
      r.pdpActive = false;
    };

    queryActive();
    if (latched()) {
      return r;
    }

    if (!r.pdpActive) {
      if (!r.apnDefined) {
        if (plan.allowPdpDefine && plan.apn != nullptr && plan.apn[0] != '\0') {
          // EXPLICIT opt-in only: exactly ONE bounded write of the configured APN.
          std::string cmd = std::string("AT+CGDCONT=1,\"IP\",\"") + plan.apn + "\"";
          std::string out;
          say("network: define the configured PDP context (single bounded write)");
          ++r.apnWrites;
          (void)at.send(cmd.c_str(), out, plan.commandTimeoutMs, plan.retries);
          if (latched()) {
            return r;
          }
          r.apnDefined = true;
          r.cid = 1;
        } else {
          r.outcome = Outcome::NoPdpDefined;
          r.reason =
              "no PDP context with an APN is DEFINED on the modem and this build "
              "never writes an APN value; the correct APN must be provisioned on "
              "the device";
          r.elapsedMs = elapsed();
          return r;
        }
      }
      if (r.cid < 0) {
        r.cid = 1;  // the documented default context id
      }
      for (uint8_t t = 0; t < plan.maxActivateTries && !r.pdpActive; ++t) {
        if (!withinRound()) {
          boundedOut();
          return r;
        }
        char cmd[32];
        std::snprintf(cmd, sizeof(cmd), "AT+CGACT=1,%d", r.cid);
        std::string out;
        say("network: activate the existing PDP context (AT+CGACT=1,<cid>)");
        ++r.activateTries;
        (void)at.send(cmd, out, plan.commandTimeoutMs, plan.retries);
        if (latched()) {
          return r;
        }
        if (plan.pauseMs > 0) {
          delay(plan.pauseMs);
        }
        if (!withinRound()) {
          break;
        }
        queryActive();
        if (latched()) {
          return r;
        }
      }
      if (!r.pdpActive) {
        r.outcome = Outcome::ActivationFailed;
        r.reason =
            "the PDP context could not be ACTIVATED with the bounded "
            "AT+CGACT=1,<cid> attempts";
        r.elapsedMs = elapsed();
        return r;
      }
    }
  }

  r.ready = r.attached && r.pdpActive;
  if (r.ready) {
    r.outcome = Outcome::Ready;
    r.failedStage = Stage::None;
    r.reason = "attached and a PDP context is ACTIVE";
  } else {
    r.outcome = Outcome::AttachFailed;
    r.reason = "the data link could not be confirmed ready";
  }
  r.elapsedMs = elapsed();
  return r;
}

}  // namespace netrecovery
