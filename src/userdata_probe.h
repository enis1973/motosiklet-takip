#pragma once

#include <cstdint>
#include <string>

#include "at_client.h"

namespace userdataprobe {

struct Plan {
  std::string baseUrl;
  std::string allowedHost;
  int sslCfgId = 2;
  uint32_t runId = 0;
  uint32_t commandTimeoutMs = 5000;
  uint32_t urcTimeoutMs = 30000;
};

struct Exchange {
  bool urlSet = false;
  bool headerSet = false;
  bool actionAccepted = false;
  bool urcSeen = false;
  bool parsed = false;
  int status = -1;
};

struct Result {
  bool ran = false;
  bool handshakeOk = false;
  bool preconditionsOk = false;
  bool firstInitOk = false;
  Exchange baseline;
  Exchange appliedA;
  Exchange overwrittenB;
  bool firstTermOk = false;
  bool secondInitOk = false;
  Exchange afterTerm;
  bool secondTermOk = false;
  bool completed = false;
  bool desynced = false;
  std::string reason;
};

using StageFn = void (*)(void* context, const char* stage);

// True only when the plan can be used WITHOUT guessing a target: a non-empty
// https base URL on `allowedHost`, a non-zero run id and no quote/backslash.
// When false, run() transmits NOTHING (no AT and no HTTP) and reports why -- a
// probe endpoint that has not been verified on the server is never invented.
bool configured(const Plan& plan);

// Diagnostic-only sequence using non-secret X-Moto-Probe values:
// R0 no header -> R1 A -> R2 overwrite B in the same HTTPINIT session ->
// HTTPTERM/HTTPINIT -> R3 no header. Server raw-header records are required:
// the device cannot observe the modem's stored header, so this sequence only
// PRODUCES the evidence. AT+HTTPTERM being accepted is never treated as proof
// that USERDATA was cleared.
void run(AtClient& at, const Plan& plan, Result& out,
         StageFn onStage = nullptr, void* ctx = nullptr);

}  // namespace userdataprobe
