#include "https_test.h"

#include "parsers.h"

// ---------------------------------------------------------------------------
// Implementation notes (see the rules in https_test.h):
//  * The fixed URL is only ever placed inside AT+HTTPPARA="URL","...". No query
//    string, no device id and no coordinate is appended. This module never logs
//    the URL (it has no logger); the caller prints stage names + status code.
//  * Every exchange is bounded by AtClient (time + bytes). The +HTTPACTION URC
//    wait uses AtClient::waitForLine(), which is bounded and never latches a
//    desync (an unsolicited wait is not a lost-sync condition).
//  * A timeout or an oversized response latches AtClient's desync state. From
//    that point NOTHING is transmitted: the module returns at once and the
//    AtClient itself refuses every later send.
//  * AT+HTTPTERM is sent on every non-desync exit once the HTTP service was
//    initialised, so the modem is left clean.
//  * Reaching a status over https:// is transport reachability ONLY; the module
//    never claims the certificate was verified (that is a separate measurement).
// ---------------------------------------------------------------------------

namespace httpstest {

const char* outcomeText(Outcome o) {
  switch (o) {
    case Outcome::Pass:
      return "PASS";
    case Outcome::Fail:
      return "FAIL";
    case Outcome::Skip:
      return "SKIP";
    case Outcome::Unknown:
      return "UNKNOWN";
  }
  return "UNKNOWN";
}

namespace {

void reportStage(StageFn fn, void* ctx, const char* name) {
  if (fn != nullptr) {
    fn(ctx, name);
  }
}

// The A76XX HTTP service returns module errors in the +HTTPACTION <statuscode>
// field for the 7xx range. These are NOT HTTP statuses and must NEVER be
// reported as an "unexpected HTTP status". The two SSL ones observed on the
// device are classified explicitly (A76XX AT Command Manual, §16.3.2):
//   710 : the SSL session could not be started (no secure session was opened)
//   715 : the TLS handshake failed
constexpr int kA76xxSslSessionError = 710;  // "SSL session could not be started"
constexpr int kA76xxHandshakeFailed = 715;  // "Handshake failed"
constexpr int kA76xxErrMin = 700;           // module-error range (inclusive)
constexpr int kA76xxErrMax = 799;           // module-error range (inclusive)

// --- Authorized-request constants (A76XX AT manual §16.2.3, p.355) ---------
// USERDATA is the documented "customized HTTP header information" field and is
// limited to 256 characters by the manual.
constexpr size_t kMaxUserDataChars = 256;

// Fail-closed latch: set when a USERDATA header was applied (or its send failed)
// and the cleanup could NOT be confirmed. Nothing in the manual documents how to
// CLEAR/OVERWRITE it, so only a CONFIRMED AT+HTTPTERM may clear the obligation
// to latch (device evidence: run=2610210001, R0=[] R1=[A] R2=[A,B] R3=[]).
bool g_authBarrier = false;

const char* const kAuthBarrierText =
    "blocked: an HTTP USERDATA header was applied and its removal could not be "
    "confirmed (no terminal AT+HTTPTERM OK); the A76XX manual documents no way "
    "to clear or overwrite it, so no later request (and no other target) is sent";

// Marks the header as unverified and blocks every later HTTP request.
void latchAuthBarrier(Result& out) {
  g_authBarrier = true;
  out.headerMayPersist = true;
  out.authBlockReason = kAuthBarrierText;
}

// Decides the fail-closed barrier for an authorized session.
//
// `verifiedHealthFlow` (Plan::requireCleanSessionBeforeHeader) selects the only
// path that may CLEAR the obligation after a confirmed cleanup. For every other
// experimental USERDATA path the LEGACY contract applies unchanged: the barrier
// was already latched as soon as the header was applied, and this function does
// not touch it. The HTTP result itself is never modified here.
void settleAuthCleanup(Result& out, bool verifiedHealthFlow) {
  if (!out.authApplied) {
    return;  // nothing was set -> no cleanup obligation
  }
  if (!verifiedHealthFlow) {
    return;  // legacy fail-closed latch already applied for this path
  }
  const bool confirmed = out.termSent && out.termOk && !out.desynced;
  out.cleanupConfirmed = confirmed;
  if (confirmed) {
    out.headerMayPersist = false;
  } else {
    latchAuthBarrier(out);
  }
}

// True when AT+CGACT? reports at least one ACTIVE context (read-only).
bool anyActiveContext(const std::string& response) {
  parsers::PdpActivations acts;
  if (!parsers::parseCgact(response, acts) || !acts.present) {
    return false;
  }
  for (size_t i = 0; i < acts.items.size(); ++i) {
    if (acts.items[i].parsed && acts.items[i].state == 1) {
      return true;
    }
  }
  return false;
}

// Best-effort release of the HTTP service. Only called when the channel is in
// sync, so a timeout here can still latch a desync -- which is recorded.
bool releaseHttp(AtClient& at, const Plan& plan, Result& out) {
  std::string response;
  out.termSent = true;
  const bool ok = at.send("AT+HTTPTERM", response, plan.commandTimeoutMs, 1);
  out.termOk = ok;
  if (at.desynchronized()) {
    out.desynced = true;
  }
  return ok;
}

// Bounded AT handshake, shared by both entry points (fixed commands only).
// On success ATE0 is sent and true is returned; the caller still checks for a
// post-handshake desync. On failure `desynced`/`reason` describe why.
bool handshake(AtClient& at, const Plan& plan, StageFn onStage, void* ctx,
               bool& desynced, std::string& reason) {
  reportStage(onStage, ctx, "AT handshake");
  std::string response;
  bool ok = false;
  for (uint8_t attempt = 0; attempt < plan.handshakeTries; ++attempt) {
    if (at.send("AT", response, plan.handshakeTimeoutMs, 0)) {
      ok = true;
      break;
    }
    if (at.desynchronized()) {
      break;  // a timeout is a lost-sync condition: do NOT send another "AT"
    }
  }
  if (!ok) {
    desynced = at.desynchronized();
    reason = desynced ? "no AT reply; the channel is desynchronised"
                      : "no AT reply from the modem";
    return false;
  }
  std::string echo;
  (void)at.send("ATE0", echo, plan.handshakeTimeoutMs, 1);
  return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Authorized-request policy (see https_test.h).
// ---------------------------------------------------------------------------
bool authTargetAllowed(const std::string& url, const std::string& allowedHost) {
  const std::string scheme = "https://";
  if (url.size() <= scheme.size() || url.compare(0, scheme.size(), scheme) != 0) {
    return false;
  }
  if (allowedHost.empty() ||
      url.find_first_of(" \t\r\n") != std::string::npos) {
    return false;
  }
  const std::string rest = url.substr(scheme.size());
  const size_t authorityEnd = rest.find_first_of("/?#");
  const std::string authority = rest.substr(0, authorityEnd);
  if (authority.empty() || authority.find('@') != std::string::npos) {
    return false;  // no credentials in the authority
  }
  if (authority.find(':') != std::string::npos) {
    return false;  // no explicit port: the allowlist entry is compared exactly
  }
  if (authority.size() != allowedHost.size()) {
    return false;
  }
  for (size_t i = 0; i < authority.size(); ++i) {
    char a = authority[i];
    char b = allowedHost[i];
    if (a >= 'A' && a <= 'Z') {
      a = static_cast<char>(a - 'A' + 'a');
    }
    if (b >= 'A' && b <= 'Z') {
      b = static_cast<char>(b - 'A' + 'a');
    }
    if (a != b) {
      return false;
    }
  }
  return true;
}

bool authHeaderUsable(const std::string& header, std::string& reason) {
  reason.clear();
  if (header.empty()) {
    reason = "the authorized header is empty";
    return false;
  }
  if (header.size() > kMaxUserDataChars) {
    reason = "the authorized header exceeds the documented 256-character "
             "USERDATA limit";
    return false;
  }
  for (const char c : header) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7F) {
      // Includes CR/LF: a newline would end the AT command line (injection).
      reason = "the authorized header contains a control character (CR/LF or "
               "similar), which would end the AT command line";
      return false;
    }
    if (u > 0x7E) {
      reason = "the authorized header contains a non-ASCII byte";
      return false;
    }
    if (c == '"') {
      reason = "the authorized header contains a quote, which would break the "
               "quoted USERDATA argument";
      return false;
    }
    if (c == '\\') {
      reason = "the authorized header contains a backslash";
      return false;
    }
  }
  const size_t colon = header.find(':');
  if (colon == std::string::npos || colon == 0) {
    reason = "the authorized header is not a \"Name: value\" header";
    return false;
  }
  return true;
}

bool authorizationBarrierActive() { return g_authBarrier; }

void latchAuthorizationBarrierForTests() { g_authBarrier = true; }

void resetAuthorizationBarrierForTests() { g_authBarrier = false; }

// The prefix ends at the OPENING QUOTE of the argument, so the declared secret
// is the bare header value (what a mangled echo leaves behind). Including the
// quote in the command is also what makes the AT argument well-formed; the two
// must never drift apart, which is why both come from this one place.
std::string userDataPrefix() { return "AT+HTTPPARA=\"USERDATA\",\""; }

std::string userDataCommand(const std::string& header) {
  return userDataPrefix() + header + "\"";
}

void run(AtClient& at, const Plan& plan, Result& out, StageFn onStage, void* ctx) {
  out = Result();
  out.ran = true;

  // --- 0) Fail closed before ANY transmission ------------------------------
  if (authorizationBarrierActive()) {
    out.blockedByAuthBarrier = true;
    out.authBlockReason = kAuthBarrierText;
    out.tlsTransport = Outcome::Skip;
    out.reason = kAuthBarrierText;
    return;
  }

  out.authRequested = plan.experimentalAuthorizedRequest;
  if (plan.experimentalAuthorizedRequest) {
    // Only the allowed https target may receive a header...
    if (!authTargetAllowed(plan.url, plan.allowedAuthHost)) {
      out.authRefused = true;
      out.tlsTransport = Outcome::Skip;
      out.authBlockReason =
          "authorized request refused: the target is not the allowed https host";
      out.reason = out.authBlockReason;
      return;  // NOTHING was transmitted
    }
    // ...and only a value that cannot break the AT line or the limit.
    std::string why;
    if (!authHeaderUsable(plan.authHeader, why)) {
      out.authRefused = true;
      out.tlsTransport = Outcome::Skip;
      out.authBlockReason = "authorized request refused: " + why;
      out.reason = out.authBlockReason;
      return;  // NOTHING was transmitted
    }
  }

  // --- 1) Bounded AT handshake (fixed commands only) -----------------------
  {
    bool hsDesync = false;
    std::string hsReason;
    if (!handshake(at, plan, onStage, ctx, hsDesync, hsReason)) {
      out.desynced = hsDesync;
      out.reason = hsReason;
      return;
    }
    out.handshakeOk = true;
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised after the AT handshake";
    return;
  }

  // --- 2) READ-ONLY packet-data preconditions (never change APN/PDP) -------
  reportStage(onStage, ctx, "precheck AT+CGATT?");
  {
    std::string response;
    if (at.send("AT+CGATT?", response, plan.commandTimeoutMs, plan.retries)) {
      out.attached =
          (parsers::parseCgatt(response) == parsers::AttachState::Attached);
    } else {
      out.precheckInconclusive = true;
    }
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised during the attach precheck";
    return;
  }

  reportStage(onStage, ctx, "precheck AT+CGACT?");
  {
    std::string response;
    if (at.send("AT+CGACT?", response, plan.commandTimeoutMs, plan.retries)) {
      out.contextActive = anyActiveContext(response);
    } else {
      out.precheckInconclusive = true;
    }
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised during the context precheck";
    return;
  }

  if (!out.attached || !out.contextActive) {
    out.tlsTransport = Outcome::Skip;
    out.reason = out.precheckInconclusive
                     ? "packet-data preconditions could not be measured (read-only)"
                     : "needs AT+CGATT? attached and an active AT+CGACT context "
                       "(this test never activates a context)";
    return;  // never activate a context / change the APN
  }

  // --- 2b) PRE-CLEANUP (verified-health flow only) -------------------------
  // HTTPINIT alone is NOT a cleanup. Before the header is applied the session
  // must be PROVEN clean: AT+HTTPINIT -> AT+HTTPTERM (terminal OK) -> the normal
  // AT+HTTPINIT below. If that HTTPTERM is not confirmed, NO header and NO
  // AT+HTTPACTION are sent and the fail-closed barrier is latched.
  if (plan.requireCleanSessionBeforeHeader) {
    out.preCleanupRequested = true;
    reportStage(onStage, ctx, "HTTPINIT (pre-cleanup)");
    {
      std::string response;
      if (!at.send("AT+HTTPINIT", response, plan.commandTimeoutMs,
                   plan.retries)) {
        out.desynced = at.desynchronized();
        out.reason = out.desynced
                         ? "channel desynchronised at the pre-cleanup AT+HTTPINIT"
                         : "the pre-cleanup AT+HTTPINIT was rejected or failed";
        latchAuthBarrier(out);
        return;
      }
    }
    if (at.desynchronized()) {
      out.desynced = true;
      out.reason = "channel desynchronised after the pre-cleanup AT+HTTPINIT";
      latchAuthBarrier(out);
      return;
    }
    reportStage(onStage, ctx, "HTTPTERM (pre-cleanup, must be confirmed)");
    const bool preTermOk = releaseHttp(at, plan, out);
    if (!preTermOk || at.desynchronized()) {
      out.desynced = at.desynchronized();
      out.reason =
          "pre-cleanup NOT confirmed: AT+HTTPTERM did not answer a terminal OK, "
          "so an earlier USERDATA header cannot be excluded; no header and no "
          "request were sent";
      latchAuthBarrier(out);
      return;
    }
    out.preCleanupOk = true;
    // The FINAL cleanup verdict must describe the FINAL HTTPTERM below.
    out.termSent = false;
    out.termOk = false;
  }

  // --- 3) Bounded HTTPS round trip -----------------------------------------
  reportStage(onStage, ctx, "HTTPINIT");
  {
    std::string response;
    if (!at.send("AT+HTTPINIT", response, plan.commandTimeoutMs, plan.retries)) {
      out.desynced = at.desynchronized();
      out.reason = out.desynced ? "channel desynchronised at AT+HTTPINIT"
                                : "AT+HTTPINIT was rejected or failed";
      return;
    }
    out.httpInitOk = true;
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised after AT+HTTPINIT";
    return;
  }

  if (plan.sslCfgId >= 0) {
    reportStage(onStage, ctx, "HTTPPARA SSLCFG (bind TLS context)");
    {
      const std::string command = std::string("AT+HTTPPARA=\"SSLCFG\",") +
                                  std::to_string(plan.sslCfgId);
      std::string response;
      if (!at.send(command.c_str(), response, plan.commandTimeoutMs, plan.retries)) {
        out.desynced = at.desynchronized();
        out.reason = out.desynced
                         ? "channel desynchronised at AT+HTTPPARA SSLCFG"
                         : "AT+HTTPPARA=\"SSLCFG\" was rejected or failed";
        if (!out.desynced) {
          (void)releaseHttp(at, plan, out);
        }
        return;
      }
      out.sslCfgSetOk = true;
    }
    if (at.desynchronized()) {
      out.desynced = true;
      out.reason = "channel desynchronised after AT+HTTPPARA SSLCFG";
      return;
    }
  }

  reportStage(onStage, ctx, "HTTPPARA url (https)");
  {
    const std::string command =
        std::string("AT+HTTPPARA=\"URL\",\"") + plan.url + "\"";
    std::string response;
    if (!at.send(command.c_str(), response, plan.commandTimeoutMs, plan.retries)) {
      out.desynced = at.desynchronized();
      out.reason = out.desynced ? "channel desynchronised at AT+HTTPPARA"
                                : "AT+HTTPPARA was rejected or failed";
      if (!out.desynced) {
        (void)releaseHttp(at, plan, out);
      }
      return;
    }
    out.urlSetOk = true;
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised after AT+HTTPPARA";
    return;
  }

  if (plan.experimentalAuthorizedRequest) {
    reportStage(onStage, ctx, "HTTPPARA USERDATA (experimental header)");
    // The header is set EXPLICITLY for THIS request: nothing is cached and no
    // earlier value is assumed to have been cleared. sendSecret() keeps the
    // value out of the response/lastError paths (echo included). Command and
    // prefix come from the SAME helpers the tests use, so the declared secret
    // is exactly the bare header value.
    const std::string command = userDataCommand(plan.authHeader);
    const std::string prefix = userDataPrefix();
    std::string response;
    if (!at.sendSecret(command.c_str(), prefix.c_str(), response,
                       plan.commandTimeoutMs, 0)) {
      out.desynced = at.desynchronized();
      out.reason = out.desynced
                       ? "channel desynchronised at AT+HTTPPARA USERDATA"
                       : "AT+HTTPPARA=\"USERDATA\" was rejected or failed";
      // Even a clean ERROR leaves the module's header state unknown, so the
      // cleanup claim stays unverified and every later request is blocked.
      latchAuthBarrier(out);
      if (!out.desynced) {
        (void)releaseHttp(at, plan, out);
      }
      return;
    }
    out.authApplied = true;
    if (!plan.requireCleanSessionBeforeHeader) {
      // LEGACY experimental USERDATA path: the previous fail-closed contract is
      // unchanged -- latch as soon as the header was applied.
      latchAuthBarrier(out);
    }
    // Verified-health flow: the verdict is decided by settleAuthCleanup() at
    // every exit below (a CONFIRMED final AT+HTTPTERM is required).
    if (at.desynchronized()) {
      out.desynced = true;
      out.reason = "channel desynchronised after AT+HTTPPARA USERDATA";
      settleAuthCleanup(out, plan.requireCleanSessionBeforeHeader);
      return;
    }
  }

  reportStage(onStage, ctx, "HTTPACTION=0 (GET)");
  std::string actionResponse;
  // "Attempted" means the command was WRITTEN to the module; the terminal OK
  // (actionAccepted) and the parsed URC are reported separately.
  out.actionTransmitted = true;
  {
    if (!at.send("AT+HTTPACTION=0", actionResponse, plan.commandTimeoutMs,
                 plan.retries)) {
      out.desynced = at.desynchronized();
      out.reason = out.desynced ? "channel desynchronised at AT+HTTPACTION"
                                : "AT+HTTPACTION was rejected or failed";
      if (!out.desynced) {
        (void)releaseHttp(at, plan, out);
      }
      settleAuthCleanup(out, plan.requireCleanSessionBeforeHeader);
      return;
    }
    out.actionAccepted = true;
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised after AT+HTTPACTION";
    settleAuthCleanup(out, plan.requireCleanSessionBeforeHeader);
    return;
  }

  // The URC may already sit inside the AT+HTTPACTION answer, or arrive later.
  parsers::HttpAction action;
  bool haveAction = false;
  if (parsers::parseHttpAction(actionResponse, action) && action.present) {
    haveAction = true;
  } else {
    reportStage(onStage, ctx, "wait for +HTTPACTION URC");
    std::string urc;
    if (at.waitForLine(plan.urcTimeoutMs, "+HTTPACTION:", urc)) {
      out.urcSeen = true;
      haveAction = parsers::parseHttpAction(urc, action) && action.present;
    }
  }

  reportStage(onStage, ctx, "interpret result");
  if (haveAction && action.parsed) {
    out.parsed = true;
    out.status = action.status;
    out.datalen = action.datalen;
    if (action.status >= 100 && action.status <= 599) {
      // Transport reachability only; NOT a certificate-verification claim.
      out.tlsTransport = Outcome::Pass;
      out.reason = "a valid HTTP status was returned for the https:// URL";
    } else if (action.status == 0) {
      out.tlsTransport = Outcome::Fail;
      out.reason =
          "status 0: the request failed before any HTTP status (TLS handshake, "
          "DNS or connection; AT+HTTPACTION does not separate them)";
    } else if (action.status == kA76xxSslSessionError) {
      // 710 is an A76XX MODULE error, not an HTTP status.
      out.tlsTransport = Outcome::Fail;
      out.reason =
          "status 710 (A76XX): the SSL session could not be started -- the "
          "secure session was never opened, so no HTTP status exists.";
    } else if (action.status == kA76xxHandshakeFailed) {
      // 715 is an A76XX MODULE error, not an HTTP status.
      out.tlsTransport = Outcome::Fail;
      out.reason =
          "status 715 (A76XX): the TLS handshake failed -- the certificate / "
          "cipher negotiation did not complete, so no HTTP status exists.";
    } else if (action.status >= kA76xxErrMin && action.status <= kA76xxErrMax) {
      // Any other 7xx A76XX SSL/HTTP module error (e.g. a CA/verify error).
      out.tlsTransport = Outcome::Fail;
      out.reason =
          "status " + std::to_string(action.status) +
          " (A76XX SSL/HTTP module error): the secure request failed before any "
          "HTTP status. This is NOT an HTTP status.";
    } else {
      out.tlsTransport = Outcome::Unknown;
      out.reason =
          "unrecognized status value (neither an HTTP status nor a known A76XX "
          "SSL error)";
    }
  } else {
    out.tlsTransport = Outcome::Unknown;
    out.reason =
        "no usable +HTTPACTION within the bounded window (timeout); the TLS/HTTP "
        "result is inconclusive";
  }

  // --- 4) ALWAYS clean up (bounded), unless the channel lost sync ----------
  if (out.httpInitOk && !out.desynced) {
    reportStage(onStage, ctx, "HTTPTERM");
    (void)releaseHttp(at, plan, out);
  }
  // The cleanup verdict is SEPARATE from the HTTP result above.
  settleAuthCleanup(out, plan.requireCleanSessionBeforeHeader);
}

// ---------------------------------------------------------------------------
// READ-ONLY TLS precheck (see the rules in https_test.h).
// ---------------------------------------------------------------------------
void runTlsPrecheck(AtClient& at, const Plan& plan, TlsPrecheck& out,
                    StageFn onStage, void* ctx) {
  out = TlsPrecheck();
  out.ran = true;
  out.contextIndex = 0;  // AT+CSSLCFG=0: the default context

  // --- 1) Bounded AT handshake (fixed commands only) -----------------------
  {
    bool hsDesync = false;
    std::string hsReason;
    if (!handshake(at, plan, onStage, ctx, hsDesync, hsReason)) {
      out.desynced = hsDesync;
      out.reason = hsReason;
      return;
    }
    out.handshakeOk = true;
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised after the AT handshake";
    return;
  }

  // --- 2) AT+CSSLCFG=0 : read the DEFAULT TLS context (READ-ONLY) ----------
  reportStage(onStage, ctx, "read AT+CSSLCFG=0");
  {
    std::string response;
    if (at.send("AT+CSSLCFG=0", response, plan.commandTimeoutMs, plan.retries)) {
      out.sslcfgRead = true;
      parsers::CsslcfgContext read;
      if (parsers::parseCsslcfg(response, read)) {
        out.sslcfgPresent = read.present;
        out.sslcfgParsed = read.parsed;
        if (read.parsed) {
          out.contextIndex = read.index;
          out.sslversion = read.sslversion;
          out.authmode = read.authmode;
          out.ignorelocaltime = read.ignorelocaltime;
          out.negotiatetime = read.negotiatetime;
          out.caFile = read.caFile;
          out.enableSni = read.enableSni;
          out.caAssigned = read.caAssigned();
        }
      }
    } else {
      out.precheckInconclusive = true;
    }
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised while reading AT+CSSLCFG=0";
    return;
  }

  // --- 3) AT+CCLK? : read the modem clock (READ-ONLY) ----------------------
  reportStage(onStage, ctx, "read AT+CCLK?");
  {
    std::string response;
    if (at.send("AT+CCLK?", response, plan.commandTimeoutMs, plan.retries)) {
      out.clockRead = true;
      parsers::ModemClock read;
      if (parsers::parseCclk(response, read)) {
        out.clockParsed = read.parsed;
        out.clock = read.clock;
        out.clockLooksUnset = read.looksUnset;
      }
    } else {
      out.precheckInconclusive = true;
    }
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised while reading AT+CCLK?";
    return;
  }

  // --- 4) AT+CCERTLIST : list the certificate files (READ-ONLY) ------------
  reportStage(onStage, ctx, "read AT+CCERTLIST");
  {
    std::string response;
    if (at.send("AT+CCERTLIST", response, plan.commandTimeoutMs, plan.retries)) {
      out.certListRead = true;
      parsers::CertList list;
      if (parsers::parseCertList(response, list)) {
        out.certCount = list.files.size();
        out.certListWellFormed = list.wellFormed;
      }
      out.certListDetail = list.detail;
    } else {
      out.precheckInconclusive = true;
    }
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised while reading AT+CCERTLIST";
    return;
  }

  // --- 5) Classification (REPORT ONLY; nothing is written) -----------------
  reportStage(onStage, ctx, "classify TLS context");
  if (!out.sslcfgParsed) {
    out.reason =
        out.sslcfgRead
            ? "AT+CSSLCFG=0 answered but the context could not be parsed"
            : "AT+CSSLCFG=0 could not be read; the read-only precheck is "
              "inconclusive";
  } else if (out.authmode == 0) {
    out.reason =
        "authmode 0: this TLS context does NOT verify the server certificate, "
        "so a 719/CA-missed error cannot explain the handshake failure";
  } else if (!out.caAssigned) {
    out.reason =
        "authmode requires a CA but NO CA file is assigned; the module can then "
        "fail the handshake or report \"CA missed\" (719)";
  } else {
    out.reason = "TLS context read; the verification-relevant fields are "
                 "reported above";
  }
  if (out.clockRead && !out.clockParsed) {
    out.reason += "; the modem clock could not be parsed";
  }
}

}  // namespace httpstest
