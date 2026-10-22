#pragma once

#include <cstdint>
#include <string>

#include "at_client.h"
#include "health_report.h"

// ---------------------------------------------------------------------------
// Bounded health-report transport (Arduino-free, host-testable).
//
// DEFAULT OFF and UNCONFIGURED. With `enabled == false`, or with an empty
// endpoint/host, NOT ONE AT byte is transmitted: the module returns Disabled /
// NotConfigured.
//
// DEVICE AUTHENTICATION IS A RUNTIME INJECTION. The credential is supplied at
// run time through Plan::credentialProvider (never stored in config, the URL,
// the query or a log). With NO provider the production entry point transmits
// NOT ONE AT byte and returns Blocked -- no boolean can bypass that gate.
//
// The header is exactly ONE `X-Moto-Auth: <credential>` line, applied through
// the EXISTING transport (httpstest::run + AtClient::sendSecret, the USERDATA
// field) -- no second HTTP engine is written here. The server contract
// (deploy/health-service) accepts the credential ONLY in that header and
// rejects credentials in the query.
//
// DEVICE EVIDENCE that shapes the session rules (run=2610210001; NOT generalized
// to other firmware/modem versions): R0=[] , R1=[A] , R2=[A,B] , HTTPTERM+INIT ,
// R3=[]. Therefore: USERDATA ACCUMULATES (never set twice in one session) and a
// CONFIRMED AT+HTTPTERM is the only cleanup claim. A clean session is prepared
// (HTTPINIT + SSLCFG + URL) BEFORE the header is applied, and the cleanup verdict
// is kept separate from the HTTP result; if the cleanup is not confirmed the
// shared authorization barrier stays latched and later position/health requests
// stop.
//
// Rules encoded here:
//   * the existing healthreport::buildQuery() serializer is the ONLY source of
//     the query string; the caller supplies the snapshot (identity + values);
//   * the target is validated by EXACT host AND port match (https only), with no
//     fragment and no credentials in the URL. A missing port means 443; the URL
//     must contain no quote/backslash/control character (AT injection);
//   * PREPARATION, ATTEMPT and ACCEPTANCE are separate: `prepared` (HTTPINIT +
//     SSLCFG + URL), `actionAttempted` (AT+HTTPACTION transmitted) and `accepted`
//     (a parsed 2xx). A prepared-but-unattempted request is NOT an attempt;
//   * the production authorization barrier is honored: if it is latched, NO
//     request is made (Blocked);
//   * the credential header is never logged, never placed in the URL/query and
//     scrubbed from every reported response by AtClient::sendSecret();
//   * position queue/counters, tracking, quality and TLS policy are untouched.
// ---------------------------------------------------------------------------

namespace healthsend {

enum class Outcome : uint8_t {
  Disabled = 0,      // plan.enabled == false (the default): nothing sent
  NotConfigured,     // enabled but no endpoint/host: nothing sent
  InvalidTarget,     // https/host/port/fragment/credential check failed
  Blocked,           // query unbuildable, auth barrier latched, or no runtime
                     // credential: nothing sent
  Sent,              // the HTTP action was ATTEMPTED and a status came back
  Failed,            // preparation or the action attempt failed
  Desynced,          // the AT channel lost sync (nothing further is sent)
};

// Supplies the device credential at RUN TIME. It fills `credentialOut` with the
// BARE value of the X-Moto-Auth header (the server compares a SHA-256 digest of
// the presented value) and `why` with a value-free reason on failure. Nothing is
// cached: the value lives only for the duration of one request.
using CredentialFn = bool (*)(std::string& credentialOut, std::string& why,
                              void* ctx);

struct Plan {
  bool enabled = false;          // DEFAULT OFF
  std::string url;               // full endpoint URL; empty = unconfigured
  std::string allowedHost;       // exact host the endpoint must use
  int allowedPort = 443;         // exact port (a URL without a port means 443)
  int sslCfgId = 2;              // the verified TLS context
  uint32_t commandTimeoutMs = 5000;
  uint32_t urcTimeoutMs = 30000;
  uint8_t retries = 1;

  // RUNTIME credential path (no provider = no request, zero AT bytes).
  CredentialFn credentialProvider = nullptr;
  void* credentialCtx = nullptr;
};

// The ONE header name the server contract accepts (deploy/health-service).
const char* authHeaderName();

struct Result {
  bool ran = false;
  Outcome outcome = Outcome::Disabled;

  // PREPARATION vs ATTEMPT vs ACCEPTANCE (never conflated).
  bool handshakeOk = false;
  bool prepared = false;        // HTTPINIT + SSLCFG + URL were accepted
  bool actionAttempted = false; // AT+HTTPACTION was actually transmitted
  bool parsed = false;          // a usable +HTTPACTION line arrived
  bool accepted = false;        // status is 2xx (the ONLY success)
  bool httpOk = false;          // identical to `accepted` (compat name)
  int status = -1;              // HTTP status (or the A76XX 7xx code)
  bool desynced = false;
  bool blockedByAuthBarrier = false;  // an earlier header blocks this request
  std::string reason;           // short, value-free (never the URL/query)

  // --- AUTHORIZED-SESSION facts (kept SEPARATE from the HTTP result) -------
  // Pre-cleanup: the session must be PROVEN clean (HTTPINIT -> HTTPTERM OK ->
  // HTTPINIT) BEFORE the header is applied. HTTPINIT alone is not a cleanup.
  bool preCleanupConfirmed = false;
  bool authApplied = false;     // the single X-Moto-Auth header was accepted
  bool cleanupSent = false;     // AT+HTTPTERM was transmitted
  bool cleanupConfirmed = false;// ... and confirmed with a terminal OK
  bool headerMayPersist = false;// the cleanup is NOT confirmed -> barrier latched
  std::string cleanupReason;    // short, value-free (never the credential)
};

// Test seam: a transport that performs the request for an ALREADY validated
// URL and fills `out`. Production passes nullptr, which selects the BUILT-IN
// transport (httpstest::run over the existing AtClient); only tests inject a
// double.
using TransportFn = void (*)(const std::string& url, Result& out, void* ctx);

using StageFn = void (*)(void* ctx, const char* stage);

// Pure: true only for an https URL whose host equals `allowedHost` (case-
// insensitive) and whose port equals `allowedPort` (absent port = 443), with no
// fragment, no userinfo, and no quote/backslash/control character.
bool validateTarget(const std::string& url, const std::string& allowedHost,
                    int allowedPort, std::string& reason);

// PRODUCTION entry point: uses the built-in httpstest transport. Without a
// runtime credential provider it transmits NOT ONE AT byte and returns Blocked.
void send(AtClient& at, const Plan& plan, const healthreport::Snapshot& snapshot,
          Result& out, StageFn onStage = nullptr, void* ctx = nullptr);

// Same checks and the same credential gate, but with an INJECTED transport (a
// nullptr selects the built-in one, i.e. it behaves exactly like send()).
void sendWithTransport(AtClient& at, const Plan& plan,
                       const healthreport::Snapshot& snapshot, Result& out,
                       TransportFn transport, void* transportCtx,
                       StageFn onStage = nullptr, void* ctx = nullptr);

const char* outcomeText(Outcome o);

}  // namespace healthsend
