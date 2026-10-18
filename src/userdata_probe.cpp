#include "userdata_probe.h"

#include "https_test.h"
#include "parsers.h"

namespace userdataprobe {
namespace {

void stage(StageFn fn, void* ctx, const char* text) {
  if (fn != nullptr) fn(ctx, text);
}

bool sendFixed(AtClient& at, const char* command, uint32_t timeoutMs) {
  std::string response;
  return at.send(command, response, timeoutMs, 0);
}

bool setSslCfg(AtClient& at, const Plan& plan) {
  if (plan.sslCfgId < 0) return true;
  const std::string cmd = std::string("AT+HTTPPARA=\"SSLCFG\",") +
                          std::to_string(plan.sslCfgId);
  std::string response;
  return at.send(cmd.c_str(), response, plan.commandTimeoutMs, 0);
}

std::string requestUrl(const Plan& plan, unsigned stepNo) {
  const char sep = plan.baseUrl.find('?') == std::string::npos ? '?' : '&';
  return plan.baseUrl + sep + "run=" + std::to_string(plan.runId) +
         "&step=" + std::to_string(stepNo);
}

bool safeUrl(const std::string& url, const std::string& allowedHost) {
  return httpstest::authTargetAllowed(url, allowedHost) &&
         url.find('"') == std::string::npos &&
         url.find('\\') == std::string::npos;
}

bool setUrl(AtClient& at, const Plan& plan, unsigned stepNo, Exchange& out) {
  const std::string url = requestUrl(plan, stepNo);
  if (!safeUrl(url, plan.allowedHost)) return false;
  const std::string cmd = std::string("AT+HTTPPARA=\"URL\",\"") + url + "\"";
  std::string response;
  out.urlSet = at.send(cmd.c_str(), response, plan.commandTimeoutMs, 0);
  return out.urlSet;
}

bool setSyntheticHeader(AtClient& at, const Plan& plan, char marker,
                        Exchange& out) {
  const std::string value = std::string("X-Moto-Probe: ") + marker + "-" +
                            std::to_string(plan.runId);
  std::string why;
  if (!httpstest::authHeaderUsable(value, why)) return false;
  const std::string cmd = httpstest::userDataCommand(value);
  const std::string prefix = httpstest::userDataPrefix();
  std::string response;
  out.headerSet = at.sendSecret(cmd.c_str(), prefix.c_str(), response,
                                plan.commandTimeoutMs, 0);
  return out.headerSet;
}

bool action(AtClient& at, const Plan& plan, Exchange& out) {
  std::string response;
  if (!at.send("AT+HTTPACTION=0", response, plan.commandTimeoutMs, 0)) return false;
  out.actionAccepted = true;
  parsers::HttpAction parsed;
  if (parsers::parseHttpAction(response, parsed) && parsed.present) {
    out.parsed = true;
    out.status = parsed.status;
    return true;
  }
  std::string urc;
  if (!at.waitForLine(plan.urcTimeoutMs, "+HTTPACTION:", urc)) return false;
  out.urcSeen = true;
  out.parsed = parsers::parseHttpAction(urc, parsed) && parsed.present;
  if (out.parsed) out.status = parsed.status;
  return out.parsed;
}

// The REAL probe endpoint answers 200 only. Anything else -- 503 from a proxy,
// a 7xx module/TLS error (710/715), a 4xx -- or a result that could not be
// parsed at all is a FAILED exchange: the sequence must stop THERE, before
// another USERDATA header is written.
constexpr int kSuccessStatus = 200;

bool exchange(AtClient& at, const Plan& plan, unsigned stepNo,
              char headerMarker, Exchange& out) {
  if (headerMarker != '\0' && !setSyntheticHeader(at, plan, headerMarker, out)) {
    return false;
  }
  if (!setUrl(at, plan, stepNo, out)) return false;
  if (!action(at, plan, out)) return false;
  return out.status == kSuccessStatus;
}

bool init(AtClient& at, const Plan& plan) {
  return sendFixed(at, "AT+HTTPINIT", plan.commandTimeoutMs) && setSslCfg(at, plan);
}

bool term(AtClient& at, const Plan& plan) {
  return sendFixed(at, "AT+HTTPTERM", plan.commandTimeoutMs);
}

bool configuredFor(const Plan& plan, std::string* why) {
  if (plan.baseUrl.empty() || plan.allowedHost.empty()) {
    if (why != nullptr) {
      *why = "the USERDATA probe target is NOT configured (no probe URL/host): "
             "the endpoint and its raw-header capture are unverified, so no "
             "AT/HTTP request was sent";
    }
    return false;
  }
  if (plan.runId == 0) {
    if (why != nullptr) {
      *why = "the USERDATA probe run id is 0 (unconfigured); nothing was sent";
    }
    return false;
  }
  if (plan.baseUrl.find('#') != std::string::npos) {
    if (why != nullptr) {
      *why = "the USERDATA probe target contains a URL fragment (#), which is "
             "not allowed; nothing was sent";
    }
    return false;
  }
  for (unsigned i = 0; i < 4; ++i) {
    if (!safeUrl(requestUrl(plan, i), plan.allowedHost)) {
      if (why != nullptr) {
        *why = "the USERDATA probe target is not the allowed https host (no "
               "credentials/port/quote allowed); nothing was sent";
      }
      return false;
    }
  }
  return true;
}

}  // namespace

bool configured(const Plan& plan) { return configuredFor(plan, nullptr); }

void run(AtClient& at, const Plan& plan, Result& out, StageFn onStage, void* ctx) {
  out = Result();
  out.ran = true;
  std::string why;
  if (!configuredFor(plan, &why)) {
    out.reason = why;
    return;
  }

  stage(onStage, ctx, "probe AT handshake");
  if (!sendFixed(at, "AT", plan.commandTimeoutMs)) {
    out.desynced = at.desynchronized();
    out.reason = "probe AT handshake failed";
    return;
  }
  out.handshakeOk = true;
  (void)sendFixed(at, "ATE0", plan.commandTimeoutMs);

  stage(onStage, ctx, "probe packet-data preconditions");
  std::string attach;
  std::string active;
  if (!at.send("AT+CGATT?", attach, plan.commandTimeoutMs, 0) ||
      parsers::parseCgatt(attach) != parsers::AttachState::Attached ||
      !at.send("AT+CGACT?", active, plan.commandTimeoutMs, 0)) {
    out.desynced = at.desynchronized();
    out.reason = "probe packet-data preconditions not verified";
    return;
  }
  parsers::PdpActivations acts;
  bool anyActive = false;
  if (parsers::parseCgact(active, acts) && acts.present) {
    for (const auto& item : acts.items) {
      if (item.parsed && item.state == 1) anyActive = true;
    }
  }
  if (!anyActive) {
    out.reason = "probe has no active PDP context";
    return;
  }
  out.preconditionsOk = true;

  // Which step stopped the sequence. Reported explicitly, because an accepted
  // AT+HTTPTERM is best-effort cleanup and is NOT evidence for anything.
  const char* failedAt = "";
  int failedStatus = -1;
  bool requestFailed = false;

  stage(onStage, ctx, "R0 baseline: no USERDATA");
  failedAt = "the first HTTPINIT";
  out.firstInitOk = init(at, plan);
  if (!out.firstInitOk) goto fail;
  failedAt = "R0 (step=0)";
  requestFailed = true;
  if (!exchange(at, plan, 0, '\0', out.baseline)) {
    failedStatus = out.baseline.status;
    goto fail;
  }
  if (plan.sequence == Sequence::BaselineOnly) {
    // EXACTLY ONE request, and it carries NO USERDATA header: the R1/R2/R3 steps
    // (which WRITE synthetic headers) are never reached in this mode.
    failedAt = "the final HTTPTERM";
    requestFailed = false;
    out.firstTermOk = term(at, plan);
    if (!out.firstTermOk) goto fail;
    // Reached only after R0 answered 200 AND HTTPTERM was confirmed.
    out.completed = true;
    out.reason =
        "baseline-only probe complete: ONE headerless request (step=0) answered "
        "HTTP 200, no USERDATA header was written; interpret only the server "
        "evidence";
    return;
  }

  stage(onStage, ctx, "R1 apply synthetic A");
  failedAt = "R1 (step=1, synthetic A)";
  requestFailed = true;
  if (!exchange(at, plan, 1, 'A', out.appliedA)) {
    failedStatus = out.appliedA.status;
    goto fail;
  }
  stage(onStage, ctx, "R2 overwrite with synthetic B");
  failedAt = "R2 (step=2, synthetic B)";
  requestFailed = true;
  if (!exchange(at, plan, 2, 'B', out.overwrittenB)) {
    failedStatus = out.overwrittenB.status;
    goto fail;
  }

  stage(onStage, ctx, "HTTPTERM then HTTPINIT");
  failedAt = "the first HTTPTERM";
  requestFailed = false;
  out.firstTermOk = term(at, plan);
  if (!out.firstTermOk) goto fail;
  failedAt = "the second HTTPINIT";
  out.secondInitOk = init(at, plan);
  if (!out.secondInitOk) goto fail;
  stage(onStage, ctx, "R3 after HTTPTERM: no USERDATA");
  failedAt = "R3 (step=3)";
  requestFailed = true;
  if (!exchange(at, plan, 3, '\0', out.afterTerm)) {
    failedStatus = out.afterTerm.status;
    goto fail;
  }
  failedAt = "the second HTTPTERM";
  requestFailed = false;
  out.secondTermOk = term(at, plan);
  if (!out.secondTermOk) goto fail;

  out.completed = true;
  out.reason = "probe complete; interpret only the server raw-header evidence";
  return;

fail:
  out.desynced = at.desynchronized();
  if (!out.desynced) {
    if (out.secondInitOk) out.secondTermOk = term(at, plan);
    else if (out.firstInitOk) out.firstTermOk = term(at, plan);
  }
  if (out.desynced) {
    out.reason = "probe stopped: AT channel desynchronised";
    return;
  }
  std::string stopped = std::string("probe stopped at ") + failedAt;
  if (!requestFailed) {
    stopped += ": the AT command did not complete";
  } else if (failedStatus >= 0) {
    stopped += ": the request returned HTTP " + std::to_string(failedStatus) +
               " (only 200 counts as success), so no further USERDATA header "
               "was written";
  } else {
    stopped +=
        ": no parseable +HTTPACTION result (only 200 counts as success), so no "
        "further USERDATA header was written";
  }
  stopped += "; the HTTPTERM above is best-effort and is NOT proof of cleanup";
  out.reason = stopped;
}

}  // namespace userdataprobe
