#include "health_send.h"

#include <algorithm>

#include "https_test.h"

namespace healthsend {
namespace {

const std::string kScheme = "https://";

char toLowerAscii(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equalsIgnoreCase(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (toLowerAscii(a[i]) != toLowerAscii(b[i])) {
      return false;
    }
  }
  return true;
}

bool isHostChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '.' || c == '-';
}

bool parsePort(const std::string& text, int& out) {
  if (text.empty() || text.size() > 5) {
    return false;
  }
  int value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') {
      return false;
    }
    value = value * 10 + (c - '0');
  }
  if (value <= 0 || value > 65535) {
    return false;
  }
  out = value;
  return true;
}

void reportStage(StageFn fn, void* ctx, const char* name) {
  if (fn != nullptr) {
    fn(ctx, name);
  }
}

// Context of the BUILT-IN transport: the shared AtClient, the plan (timeouts,
// TLS context, allowlist) and the single header for this request. The header is
// a local copy that dies with the call and is never logged.
struct BuiltInCtx {
  AtClient* at = nullptr;
  const Plan* plan = nullptr;
  std::string header;
};

// The built-in production transport. It REUSES the existing bounded https
// transport (httpstest::run) -- there is NO second HTTP engine here -- with:
//   * a CLEAN session (HTTPINIT + SSLCFG + URL) prepared before the header,
//   * exactly ONE X-Moto-Auth header for this session (USERDATA accumulates, so
//     it is never set twice),
//   * AT+HTTPTERM at the end and the cleanup verdict reported SEPARATELY.
void builtInTransport(const std::string& url, Result& out, void* ctx) {
  BuiltInCtx* c = static_cast<BuiltInCtx*>(ctx);
  httpstest::Plan hp;
  hp.url = url;
  hp.sslCfgId = c->plan->sslCfgId;
  hp.commandTimeoutMs = c->plan->commandTimeoutMs;
  hp.urcTimeoutMs = c->plan->urcTimeoutMs;
  hp.retries = c->plan->retries;
  hp.experimentalAuthorizedRequest = true;
  hp.authHeader = c->header;  // "X-Moto-Auth: <credential>"
  hp.allowedAuthHost = c->plan->allowedHost;
  // The verified-health flow ONLY: a CONFIRMED AT+HTTPTERM cleanup must precede
  // the header (HTTPINIT alone is not a cleanup). Other experimental USERDATA
  // paths keep the legacy fail-closed contract.
  hp.requireCleanSessionBeforeHeader = true;

  httpstest::Result hr;
  httpstest::run(*c->at, hp, hr, nullptr, nullptr);

  out.handshakeOk = hr.handshakeOk;
  out.prepared = hr.httpInitOk && hr.urlSetOk &&
                 (c->plan->sslCfgId < 0 || hr.sslCfgSetOk);
  out.actionAttempted = hr.actionTransmitted;
  out.parsed = hr.parsed;
  out.status = hr.status;
  out.desynced = hr.desynced;
  out.blockedByAuthBarrier = hr.blockedByAuthBarrier;
  out.preCleanupConfirmed = hr.preCleanupOk;
  out.authApplied = hr.authApplied;
  out.cleanupSent = hr.termSent;
  out.cleanupConfirmed = hr.cleanupConfirmed;
  out.headerMayPersist = hr.headerMayPersist;
  if (out.headerMayPersist) {
    out.cleanupReason =
        "cleanup NOT confirmed: no terminal AT+HTTPTERM OK; the shared "
        "authorization barrier is latched (later position/health HTTP stops)";
  } else if (out.cleanupConfirmed) {
    out.cleanupReason =
        "cleanup confirmed by AT+HTTPTERM (device evidence, run=2610210001; "
        "not generalized)";
  } else if (!out.authApplied) {
    out.cleanupReason = "no header was applied, no cleanup obligation";
  } else {
    out.cleanupReason = "cleanup not observed";
  }
  out.reason = hr.reason;  // value-free, never the URL/query/credential
}

}  // namespace

const char* authHeaderName() { return "X-Moto-Auth"; }

const char* outcomeText(Outcome o) {
  switch (o) {
    case Outcome::Disabled:
      return "disabled";
    case Outcome::NotConfigured:
      return "not-configured";
    case Outcome::InvalidTarget:
      return "invalid-target";
    case Outcome::Blocked:
      return "blocked";
    case Outcome::Sent:
      return "sent";
    case Outcome::Failed:
      return "failed";
    case Outcome::Desynced:
      return "desynced";
  }
  return "unknown";
}

bool validateTarget(const std::string& url, const std::string& allowedHost,
                    int allowedPort, std::string& reason) {
  reason.clear();
  if (allowedHost.empty() || allowedPort <= 0 || allowedPort > 65535) {
    reason = "health target allowlist is empty";
    return false;
  }
  if (url.size() <= kScheme.size() || url.compare(0, kScheme.size(), kScheme) != 0) {
    reason = "health URL is not https";
    return false;
  }
  for (const char c : url) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7F) {
      reason = "health URL contains a control character";
      return false;
    }
    if (c == '"' || c == '\\') {
      reason = "health URL contains a quote or backslash";
      return false;
    }
  }
  if (url.find('#') != std::string::npos) {
    reason = "health URL contains a fragment";
    return false;
  }

  const std::string rest = url.substr(kScheme.size());
  const size_t authorityEnd = rest.find_first_of("/?");
  const std::string authority = rest.substr(0, authorityEnd);
  if (authority.empty()) {
    reason = "health URL has no host";
    return false;
  }
  if (authority.find('@') != std::string::npos) {
    reason = "health URL contains credentials";
    return false;
  }

  std::string host = authority;
  int port = 443;  // a URL without a port means the default https port
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos) {
    host = authority.substr(0, colon);
    if (!parsePort(authority.substr(colon + 1), port)) {
      reason = "health URL has an invalid port";
      return false;
    }
  }
  if (host.empty()) {
    reason = "health URL has no host";
    return false;
  }
  for (const char c : host) {
    if (!isHostChar(c)) {
      reason = "health URL host has an invalid character";
      return false;
    }
  }
  if (!equalsIgnoreCase(host, allowedHost)) {
    reason = "health URL host is not the allowed host";
    return false;
  }
  if (port != allowedPort) {
    reason = "health URL port does not match the allowed port";
    return false;
  }
  return true;
}

void sendWithTransport(AtClient& at, const Plan& plan,
                       const healthreport::Snapshot& snapshot, Result& out,
                       TransportFn transport, void* transportCtx,
                       StageFn onStage, void* ctx) {
  out = Result();
  out.ran = true;

  // --- Preconditions that transmit NOTHING ---------------------------------
  if (!plan.enabled) {
    out.outcome = Outcome::Disabled;
    out.reason = "health transport is DISABLED (default off); nothing transmitted";
    return;
  }
  if (plan.url.empty() || plan.allowedHost.empty()) {
    out.outcome = Outcome::NotConfigured;
    out.reason =
        "health endpoint is NOT configured (empty URL/host); nothing transmitted";
    return;
  }
  std::string why;
  if (!validateTarget(plan.url, plan.allowedHost, plan.allowedPort, why)) {
    out.outcome = Outcome::InvalidTarget;
    out.reason = why + "; nothing transmitted";
    return;
  }
  if (httpstest::authorizationBarrierActive()) {
    out.outcome = Outcome::Blocked;
    out.blockedByAuthBarrier = true;
    out.reason =
        "blocked: the USERDATA authorization barrier is latched (an earlier "
        "header's cleanup was not confirmed); no health request was sent";
    return;
  }

  std::string query;
  std::string buildWhy;
  if (!healthreport::buildQuery(snapshot, query, buildWhy)) {
    out.outcome = Outcome::Blocked;
    out.reason = "blocked: the health query could not be built (" + buildWhy +
                 "); nothing transmitted";
    return;
  }

  // The query is the ONLY appended part; the endpoint itself was validated.
  const char sep = plan.url.find('?') == std::string::npos ? '?' : '&';
  const std::string full = plan.url + sep + query;

  // --- RUNTIME credential (structural gate) --------------------------------
  // The credential is obtained HERE, for THIS call only: it is never stored in
  // config, the URL, the query or a log. Without a provider NOT ONE AT byte is
  // transmitted -- no boolean can bypass this.
  if (plan.credentialProvider == nullptr) {
    out.outcome = Outcome::Blocked;
    out.reason =
        "blocked: no runtime credential path is configured (device "
        "authentication); no AT/HTTP request was sent";
    return;
  }
  std::string credential;
  std::string credWhy;
  if (!plan.credentialProvider(credential, credWhy, plan.credentialCtx) ||
      credential.empty()) {
    out.outcome = Outcome::Blocked;
    out.reason = "blocked: the runtime credential is unavailable (" +
                 (credWhy.empty() ? std::string("empty") : credWhy) +
                 "); no AT/HTTP request was sent";
    return;
  }
  const std::string header = std::string(authHeaderName()) + ": " + credential;
  // The bare value is not needed separately any more: wipe the local copy.
  std::fill(credential.begin(), credential.end(), '\0');
  credential.clear();

  std::string headerWhy;
  if (!httpstest::authHeaderUsable(header, headerWhy)) {
    out.outcome = Outcome::Blocked;
    out.reason = "blocked: the credential header is not usable (" + headerWhy +
                 "); no AT/HTTP request was sent";
    return;
  }

  if (transport == nullptr) {
    reportStage(onStage, ctx, "health report (built-in https transport)");
    BuiltInCtx bctx;
    bctx.at = &at;
    bctx.plan = &plan;
    bctx.header = header;
    builtInTransport(full, out, &bctx);
  } else {
    reportStage(onStage, ctx, "health report (injected transport)");
    transport(full, out, transportCtx);
  }

  // PREPARATION, ATTEMPT and ACCEPTANCE are normalized here; only a parsed 2xx
  // is an accepted result, and only a transmitted HTTPACTION is an attempt.
  out.accepted = out.parsed && out.status >= 200 && out.status <= 299;
  out.httpOk = out.accepted;
  if (out.desynced) {
    out.outcome = Outcome::Desynced;
    if (out.reason.empty()) {
      out.reason = "AT channel desynchronised during the health report";
    }
    return;
  }
  if (out.blockedByAuthBarrier) {
    out.outcome = Outcome::Blocked;
    if (out.reason.empty()) {
      out.reason = "blocked: the authorization barrier is latched";
    }
    return;
  }
  if (out.actionAttempted && out.parsed) {
    out.outcome = Outcome::Sent;
  } else {
    out.outcome = Outcome::Failed;
    if (out.reason.empty()) {
      out.reason = out.actionAttempted
                       ? "health report did not return a usable HTTP result"
                       : "health request was prepared but not attempted";
    }
  }
}

void send(AtClient& at, const Plan& plan, const healthreport::Snapshot& snapshot,
          Result& out, StageFn onStage, void* ctx) {
  sendWithTransport(at, plan, snapshot, out, nullptr, nullptr, onStage, ctx);
}

}  // namespace healthsend
