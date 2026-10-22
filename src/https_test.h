#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "at_client.h"

// ---------------------------------------------------------------------------
// Bounded HTTPS reachability diagnostic (Arduino-free).
//
// This is a SEPARATE, opt-in test (its own PlatformIO environment). It does NOT
// track and it does NOT send any position, device identifier, APN or IMEI.
//
// What it does, and only this:
//   * a bounded AT handshake (fixed commands "AT" / "ATE0");
//   * a READ-ONLY packet-data precondition check (AT+CGATT? / AT+CGACT?): it
//     never activates/deactivates a context and never writes/changes the APN;
//   * ONE bounded HTTP GET to a FIXED https:// web root:
//       AT+HTTPINIT -> AT+HTTPPARA="URL",<fixed url> -> AT+HTTPACTION=0
//       -> bounded wait for the +HTTPACTION URC -> interpret the status code
//       -> AT+HTTPTERM on every non-desynchronised exit path.
//
// Honesty / safety rules encoded here:
//   * the fixed URL is the ONLY thing requested; no query string, no device id
//     and no coordinates are ever added. The URL is NEVER logged: the caller
//     prints only the status code and the test stage;
//   * every command and the URC wait are bounded (time + bytes, in AtClient);
//   * after a lost-sync (desync) latch NOTHING further is transmitted;
//   * reaching an HTTP status over https:// proves the round trip only. It does
//     NOT prove that the server certificate (CA chain + hostname) was verified
//     by the modem. The two are ALWAYS reported separately, and verification is
//     never disabled to force a pass.
//
// HTTPS is requested via the module's HTTP service by using an https:// URL.
// The EXACT A76XX HTTPS/SSL command (if any) and the certificate-verification
// configuration MUST be taken from the official A76XX AT manual and confirmed on
// the device; they are deliberately NOT hard-coded here, because such commands
// differ between SIMCom families and must never be assumed.
// ---------------------------------------------------------------------------

namespace httpstest {

// Outcome of one HTTPS attempt. Mirrors the project's summary vocabulary.
enum class Outcome { Pass, Fail, Skip, Unknown };

// Bounded parameters, injected by the caller so this module stays Arduino-free
// and fully host-testable (like AtClient's Limits).
struct Plan {
  std::string url;                 // fixed https:// web root (never logged here)
  // When >= 0 the HTTP service is bound to this TLS context with the documented
  // AT+HTTPPARA="SSLCFG",<id> of the A76XX AT manual (chapter 16/19). -1 leaves
  // the module default (context 0) unchanged.
  int sslCfgId = -1;
  uint32_t handshakeTimeoutMs = 2000;
  uint8_t handshakeTries = 5;
  uint32_t commandTimeoutMs = 5000;
  uint32_t urcTimeoutMs = 30000;   // bounded wait for the +HTTPACTION URC
  uint8_t retries = 1;             // ADDITIONAL attempts per command (clamped)

  // --- EXPERIMENTAL authorized request (A76XX AT manual §16.2.3, p.355) ----
  // USERDATA is documented there as the "customized HTTP header information"
  // field, at most 256 characters. When `experimentalAuthorizedRequest` is true
  // the header is set EXPLICITLY for THIS request (AT+HTTPPARA="USERDATA","...")
  // through AtClient::sendSecret(); it is never placed in the URL and never
  // logged.
  //
  // DEVICE EVIDENCE (one run only -- NOT generalized to other firmware/modem
  // versions): run=2610210001 produced the server records R0=[] , R1=[A] ,
  // R2=[A,B] , (HTTPTERM + HTTPINIT) , R3=[]. Two facts follow:
  //   (a) setting USERDATA does NOT replace an earlier header -- headers
  //       ACCUMULATE, so at most ONE header is set per session and never twice;
  //   (b) on that build HTTPTERM (followed by HTTPINIT) left the next request
  //       header-less, i.e. a CONFIRMED AT+HTTPTERM is the only cleanup claim
  //       this transport is allowed to make.
  // The manual still documents no way to clear/overwrite the field, so the
  // normal tracking path MUST NOT enable this, and the fail-closed barrier is
  // latched whenever the cleanup could not be CONFIRMED (HTTPTERM missing,
  // rejected or interrupted by a lost sync) -- see authorizationBarrierActive().
  bool experimentalAuthorizedRequest = false;
  std::string authHeader;       // e.g. "Authorization: Bearer <synthetic>"
  std::string allowedAuthHost;  // the ONLY host an authorized request may use

  // VERIFIED-HEALTH FLOW ONLY (default false keeps the LEGACY contract).
  // When true the transport additionally requires a CONFIRMED cleanup BEFORE the
  // header is applied: AT+HTTPINIT -> AT+HTTPTERM (terminal OK) -> AT+HTTPINIT.
  // HTTPINIT alone is NOT a cleanup, so a confirmed HTTPTERM is the only proof
  // that no earlier header survives; if it is not confirmed the header and
  // AT+HTTPACTION are NEVER sent and the fail-closed barrier is latched.
  //
  // With this flag FALSE the previous, stricter contract is UNCHANGED: the
  // barrier is latched as soon as the header is applied (settleAuthCleanup()
  // does not loosen it for any other experimental USERDATA path).
  bool requireCleanSessionBeforeHeader = false;
};

// Everything the caller needs to report the test WITHOUT the URL.
struct Result {
  bool ran = false;
  bool handshakeOk = false;
  bool attached = false;             // AT+CGATT? read-only
  bool contextActive = false;        // AT+CGACT? read-only (an active context)
  bool precheckInconclusive = false; // a precondition query did not complete
  bool httpInitOk = false;
  bool sslCfgSetOk = false;          // AT+HTTPPARA="SSLCFG",<id> was accepted
  bool urlSetOk = false;
  bool actionAccepted = false;       // AT+HTTPACTION returned a terminal OK
  // The AT+HTTPACTION command was WRITTEN to the module (it may still fail or
  // time out afterwards). This is the honest "attempted" bit: acceptance alone
  // would hide a transmitted-but-unanswered request.
  bool actionTransmitted = false;
  bool urcSeen = false;              // a +HTTPACTION line was seen
  bool parsed = false;               // that line carried a usable status
  // <statuscode> is an HTTP status (100..599), 0 (no HTTP status: the request
  // failed first), or an A76XX MODULE error in the 7xx range -- 710 = the SSL
  // session could not be started, 715 = the TLS handshake failed. The 7xx codes
  // are NOT HTTP statuses and are never reported as "unexpected HTTP status".
  int status = -1;                   // HTTP status, or an A76XX 7xx SSL error
  int datalen = -1;                  // response body length in bytes (body unread)
  bool termSent = false;             // AT+HTTPTERM was transmitted
  bool termOk = false;               // and confirmed with a terminal OK
  // True ONLY when a header had been applied and the cleanup was CONFIRMED by a
  // terminal AT+HTTPTERM OK on a channel that never lost sync. This is the only
  // cleanup claim allowed by the device evidence in Plan (run=2610210001); the
  // HTTP result itself is kept separate (`status`/`parsed`).
  bool cleanupConfirmed = false;
  // Pre-cleanup facts (Plan::requireCleanSessionBeforeHeader only): a CONFIRMED
  // AT+HTTPTERM BEFORE the header was applied. `preCleanupOk == false` means the
  // session was NOT proven clean, so no header and no request were sent.
  bool preCleanupRequested = false;
  bool preCleanupOk = false;
  bool desynced = false;             // the AT channel lost sync (nothing sent after)

  // Authorized-request state (see Plan::experimentalAuthorizedRequest).
  bool authRequested = false;        // the plan asked for an authorized request
  bool authApplied = false;          // AT+HTTPPARA="USERDATA" was accepted
  bool authRefused = false;          // refused locally; NOTHING was transmitted
  bool headerMayPersist = false;     // the cleanup could NOT be confirmed
  bool blockedByAuthBarrier = false; // an earlier header blocked this request
  std::string authBlockReason;       // why it was refused/blocked (never a value)

  // Transport reachability ONLY ("a valid HTTP status came back over the https
  // URL"). Certificate verification is a SEPARATE, hardware-confirmed statement
  // and is never inferred from this outcome.
  Outcome tlsTransport = Outcome::Skip;
  std::string reason;
};

// Optional progress callback: invoked once per stage with a short, URL-free
// stage name (for serial logging). May be nullptr.
using StageFn = void (*)(void* ctx, const char* stage);

// Runs the bounded HTTPS diagnostic. Never sends coordinates/device id; only a
// fixed URL GET. Cleans up via AT+HTTPTERM on every non-desync path. Sends
// nothing after a desync latch.
void run(AtClient& at, const Plan& plan, Result& out, StageFn onStage = nullptr,
         void* ctx = nullptr);

// ---------------------------------------------------------------------------
// Authorized-request policy (all pure, host-testable)
// ---------------------------------------------------------------------------
// The EXACT command and its non-secret prefix used for USERDATA. The prefix
// INCLUDES the opening quote, so the declared secret is the BARE header value:
// a mangled echo that drops the command name/quotes still leaves a leading
// fragment of that value, which the scrubber can remove. run() uses these two
// functions itself, so a test that builds its fake echo from them exercises the
// REAL wire format (no duplicated literal).
std::string userDataPrefix();
std::string userDataCommand(const std::string& header);

// True only when `url` is an https:// URL with NO credentials/fragment/port
// whose host equals `allowedHost` (case-insensitive). An authorized request is
// REFUSED unless this holds: the header is never sent to another target.
bool authTargetAllowed(const std::string& url, const std::string& allowedHost);

// True when `header` can be placed inside AT+HTTPPARA="USERDATA","..." within
// the documented 256-character limit: printable ASCII only, no '"', no
// backslash and no control character (so no AT command injection), and a
// non-empty "Name: value" shape. On failure `reason` explains it (value-free).
bool authHeaderUsable(const std::string& header, std::string& reason);

// Latched when an EXPERIMENTAL authorized header was applied (or its send
// failed) and the cleanup could NOT be confirmed: the removal/overwrite of
// USERDATA is not documented, so a header whose removal is unproven blocks every
// later HTTP request instead of risking that a secret is carried to a different
// target. A CONFIRMED AT+HTTPTERM (device evidence, run=2610210001) keeps the
// barrier clear. Process-wide and fail-closed; the normal tracking path never
// sets it.
bool authorizationBarrierActive();

// TEST/DIAGNOSTIC ONLY. Trips the barrier without a request, so the terminal
// behaviour of a caller can be exercised; never called by the firmware.
void latchAuthorizationBarrierForTests();

// Clears the latch. TEST/DIAGNOSTIC ONLY: on a device only a restart (or a
// firmware-verified clearing command) may justify claiming the header is gone.
void resetAuthorizationBarrierForTests();

const char* outcomeText(Outcome o);

// ---------------------------------------------------------------------------
// READ-ONLY TLS precheck (A76XX AT manual, chapter 19)
// ---------------------------------------------------------------------------
//
// A SEPARATE, bounded, READ-ONLY stage that runs BEFORE any HTTPS request. It
// sends EXACTLY three queries and NOTHING else:
//   AT+CSSLCFG=0   -- read the default TLS context (the one the HTTP service
//                     uses when AT+HTTPPARA="SSLCFG",<id> was never set)
//   AT+CCLK?       -- read the modem real-time clock
//   AT+CCERTLIST   -- list the certificate files stored on the module
//
// Rules: no SSL/certificate/clock is ever WRITTEN; NO HTTPS request (no
// AT+HTTPINIT / AT+HTTPPARA / AT+HTTPACTION) is sent; every wait is bounded;
// after a lost-sync (desync) latch NOTHING further is transmitted.
//
// The precheck only REPORTS the current configuration; it fixes nothing. It
// exists so a later 715 (TLS handshake failure) can be explained: it shows the
// TLS version, whether the server certificate is verified (authmode + CA),
// whether the modem-clock check is on, and whether SNI is enabled.
struct TlsPrecheck {
  bool ran = false;
  bool handshakeOk = false;
  bool desynced = false;

  // AT+CSSLCFG=0
  bool sslcfgRead = false;     // the command returned a terminal OK
  bool sslcfgPresent = false;  // a "+CSSLCFG:" line was seen
  bool sslcfgParsed = false;   // the numeric core fields were usable
  int contextIndex = 0;        // the index read (always 0 in this stage)
  int sslversion = -1;         // 0..4, -1 = unknown
  int authmode = -1;           // 0..3, -1 = unknown
  int ignorelocaltime = -1;    // 0/1, -1 = unknown
  int negotiatetime = -1;      // seconds, -1 = unknown
  std::string caFile;          // <ca_file> FILE NAME; empty = not assigned
  int enableSni = -1;          // 0/1, -1 = unknown
  bool caAssigned = false;     // a CA file name is assigned

  // AT+CCLK?
  bool clockRead = false;
  bool clockParsed = false;
  std::string clock;             // raw "yy/MM/dd,hh:mm:ss+zz"
  bool clockLooksUnset = false;  // heuristic (year 80, 00:00:00)

  // AT+CCERTLIST
  bool certListRead = false;  // the command returned a terminal OK
  size_t certCount = 0;       // certificate files listed (0 = none)
  bool certListWellFormed = false;
  std::string certListDetail;

  bool precheckInconclusive = false;  // a query could not complete (read-only)
  std::string reason;
};

// Runs the bounded, read-only TLS precheck. Never writes anything and never
// sends an HTTPS request. Sends nothing after a desync latch.
void runTlsPrecheck(AtClient& at, const Plan& plan, TlsPrecheck& out,
                    StageFn onStage = nullptr, void* ctx = nullptr);

}  // namespace httpstest
