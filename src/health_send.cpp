#include "health_send.h"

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

}  // namespace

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
    out.reason =
        "blocked: the experimental USERDATA barrier is latched (cleanup "
        "unverified); no health request was sent";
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

  // NO transport == NO secure device authentication. This is a structural gate:
  // no plan flag can turn it on, and NOT ONE AT byte has been sent by now.
  if (transport == nullptr) {
    (void)at;
    out.outcome = Outcome::Blocked;
    out.reason =
        "blocked: secure device authentication is NOT implemented; no AT/HTTP "
        "request was sent";
    return;
  }

  reportStage(onStage, ctx, "health report (injected transport)");
  transport(full, out, transportCtx);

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
