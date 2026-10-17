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
// SECURE DEVICE AUTHENTICATION IS NOT IMPLEMENTED. The production entry point
// therefore NEVER performs an HTTP request today: after all other preconditions
// pass it returns Blocked and transmits nothing. No boolean ("enabled",
// "authReady", ...) can bypass that gate; only an explicitly INJECTED transport
// (a test double) can, which is why the integration tests pass a fake transport.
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
//   * the URL/query (and therefore the identity) are never logged;
//   * position queue/counters, tracking, quality and TLS policy are untouched.
// ---------------------------------------------------------------------------

namespace healthsend {

enum class Outcome : uint8_t {
  Disabled = 0,      // plan.enabled == false (the default): nothing sent
  NotConfigured,     // enabled but no endpoint/host: nothing sent
  InvalidTarget,     // https/host/port/fragment/credential check failed
  Blocked,           // query unbuildable, auth barrier latched, or device
                     // authentication not implemented: nothing sent
  Sent,              // the HTTP action was ATTEMPTED and a status came back
  Failed,            // preparation or the action attempt failed
  Desynced,          // the AT channel lost sync (nothing further is sent)
};

struct Plan {
  bool enabled = false;          // DEFAULT OFF
  std::string url;               // full endpoint URL; empty = unconfigured
  std::string allowedHost;       // exact host the endpoint must use
  int allowedPort = 443;         // exact port (a URL without a port means 443)
  int sslCfgId = 2;              // the verified TLS context
  uint32_t commandTimeoutMs = 5000;
  uint32_t urcTimeoutMs = 30000;
  uint8_t retries = 1;
};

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
  std::string reason;           // short, value-free (never the URL/query)
};

// Test seam: a transport that performs the request for an ALREADY validated
// URL and fills `out`. Production passes nullptr (no authentication yet).
using TransportFn = void (*)(const std::string& url, Result& out, void* ctx);

using StageFn = void (*)(void* ctx, const char* stage);

// Pure: true only for an https URL whose host equals `allowedHost` (case-
// insensitive) and whose port equals `allowedPort` (absent port = 443), with no
// fragment, no userinfo, and no quote/backslash/control character.
bool validateTarget(const std::string& url, const std::string& allowedHost,
                    int allowedPort, std::string& reason);

// PRODUCTION entry point: performs no HTTP request (device authentication is
// not implemented) and returns Blocked after the precondition checks.
void send(AtClient& at, const Plan& plan, const healthreport::Snapshot& snapshot,
          Result& out, StageFn onStage = nullptr, void* ctx = nullptr);

// Same checks, but with an INJECTED transport. Only tests may pass a non-null
// transport; a nullptr behaves exactly like send().
void sendWithTransport(AtClient& at, const Plan& plan,
                       const healthreport::Snapshot& snapshot, Result& out,
                       TransportFn transport, void* transportCtx,
                       StageFn onStage = nullptr, void* ctx = nullptr);

const char* outcomeText(Outcome o);

}  // namespace healthsend
