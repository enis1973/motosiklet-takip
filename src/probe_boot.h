#pragma once

#include <cstdint>
#include <string>

#include "at_client.h"
#include "gnss_time.h"
#include "tls_context.h"
#include "userdata_probe.h"

// ---------------------------------------------------------------------------
// USERDATA-probe BOOT PREPARATION (Arduino-free, host-testable).
//
// The probe sequence (R0 -> R1 -> R2 -> R3) is only meaningful over a TLS
// session that is ACTUALLY certificate-verified. The probe image therefore has
// to establish, in this order and with ZERO HTTP/USERDATA traffic until all of
// it holds:
//
//   1) a TRUSTED UTC from the module's own GNSS (reuses gnsstime::run; no date
//      is invented and no fixed epoch is embedded);
//   2) the verified TLS context 2 -- clock set from that UTC and re-verified,
//      CA present/assigned, TLS1.2 + authmode=1 + SNI=1 + ignorelocaltime=0,
//      all CONFIRMED by re-reading the context (reuses tlsctx::runProvision;
//      an already-stored CA is reused, never re-downloaded);
//   3) packet-data preconditions (attached + one ACTIVE PDP context).
//
// Every stage is bounded by its own timeouts AND by Plan::budgetMs measured on
// the injected clock. If any precondition is missing the function returns with
// an explicit reason and has transmitted NEITHER AT+HTTPPARA="USERDATA" NOR
// AT+HTTPACTION. The tracking path and the production authorization barrier are
// not touched by this module.
// ---------------------------------------------------------------------------

namespace probeboot {

using StageFn = void (*)(void* ctx, const char* stage);

struct Plan {
  gnsstime::Plan gnss;        // time acquisition only (captureFix may stay false)
  tlsctx::Plan tls;           // context 2 + CA + TLS policy (trustedEpochUtc filled here)
  userdataprobe::Plan probe;  // the synthetic R0..R3 target

  // Budget for the PREPARATION (not for the probe itself). It is checked
  // BETWEEN stages only: each blocking call keeps its own fixed timeout, so a
  // single long stage MAY overshoot this value. What the budget guarantees is
  // that no NEW stage is entered once it is exceeded.
  uint32_t budgetMs = 900000;
  uint32_t commandTimeoutMs = 5000;
};

struct Result {
  enum class State : uint8_t {
    NotReady = 0,  // stopped: an explicit reason is set, no probe traffic sent
    ProbeRan = 1,  // all preconditions held and R0..R3 was executed once
  };

  State state = State::NotReady;
  bool handshakeOk = false;
  bool gnssOk = false;     // a trusted GNSS UTC was obtained
  // The modem clock was VERIFIED to be within the allowed tolerance of that UTC
  // (not merely "plausible": a different-but-usable date is NOT enough).
  bool clockOk = false;
  uint32_t clockDiffSec = 0;  // |modem clock - trusted UTC| actually measured
  bool caReused = false;   // the CA already existed -> NOT re-downloaded
  bool caOk = false;       // CA assigned to the context and listed
  bool contextOk = false;  // TLS1.2/authmode=1/SNI=1/ignorelocaltime=0 verified
  bool pdpOk = false;      // attached + an active PDP context
  bool probeRan = false;
  bool desynced = false;

  uint32_t trustedUtc = 0;
  uint32_t elapsedMs = 0;

  gnsstime::Result gnss;
  tlsctx::Result tls;
  userdataprobe::Result probe;

  std::string reason;  // explicit, value-free stop reason
};

void run(AtClient& at, at::NowFn now, at::DelayFn delay, const Plan& plan,
         Result& out, StageFn onStage = nullptr, void* ctx = nullptr);

}  // namespace probeboot
