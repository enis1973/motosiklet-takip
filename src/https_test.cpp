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

void run(AtClient& at, const Plan& plan, Result& out, StageFn onStage, void* ctx) {
  out = Result();
  out.ran = true;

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

  reportStage(onStage, ctx, "HTTPACTION=0 (GET)");
  std::string actionResponse;
  {
    if (!at.send("AT+HTTPACTION=0", actionResponse, plan.commandTimeoutMs,
                 plan.retries)) {
      out.desynced = at.desynchronized();
      out.reason = out.desynced ? "channel desynchronised at AT+HTTPACTION"
                                : "AT+HTTPACTION was rejected or failed";
      if (!out.desynced) {
        (void)releaseHttp(at, plan, out);
      }
      return;
    }
    out.actionAccepted = true;
  }
  if (at.desynchronized()) {
    out.desynced = true;
    out.reason = "channel desynchronised after AT+HTTPACTION";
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
