#pragma once

#include <cstdint>
#include <string>

#include "at_client.h"

// ---------------------------------------------------------------------------
// BOUNDED packet-data recovery for the A7670E (Arduino-free, host-testable).
//
// Purpose: after a network registration loss, a detach or a PDP de-activation,
// the tracker must be able to recover its DATA LINK -- and it must be able to do
// so WITHOUT a modem reset on every failure and WITHOUT ever touching the APN
// value the device was provisioned with.
//
// The recovery separates FOUR distinct conditions instead of collapsing them
// into one "no network" verdict, because each has a different remedy:
//
//   1. SIM            AT+CPIN?      -> is the card readable and READY?
//   2. REGISTRATION   AT+CREG? / AT+CEREG?  -> is the modem registered?
//   3. ATTACH         AT+CGATT?     -> is the packet domain attached?
//   4. PDP            AT+CGDCONT? / AT+CGACT?
//                                   -> is a context DEFINED (APN present) and
//                                      ACTIVE?
//
// Recovery actions use the STANDARD 3GPP commands the module documents:
//   * AT+CGATT=1        re-attach to the packet domain (no APN involved);
//   * AT+CGACT=1,<cid>  activate the EXISTING context on its EXISTING APN.
// Nothing else is written. In particular the APN VALUE is NEVER changed or
// created unless the caller explicitly opts in by supplying an APN and setting
// Plan::allowPdpDefine; the default (no APN supplied) means: if no context is
// defined, the recovery REPORTS that honestly and writes nothing (an APN value
// must never be invented by the firmware).
//
// Every step is bounded three times: per command timeout, per action retry cap,
// and by a hard wall-clock cap for the whole round (Plan::maxRoundMs). A round
// never power-cycles the modem and never resets it. On an AT-channel desync the
// round stops immediately (Result::desynced) and transmits nothing further --
// the AtClient latch already refuses every later command.
//
// PRIVACY: the APN VALUE, the assigned IP address and the IMEI are never stored,
// logged or returned. Only the presence of an APN, the context id, the state
// flags and a short reason text leave this module.
// ---------------------------------------------------------------------------

namespace netrecovery {

// Which precondition the round was examining when it stopped.
enum class Stage {
  None,
  Sim,
  Registration,
  Attach,
  Pdp,
};

const char* stageText(Stage s);

enum class Outcome {
  NotAttempted,
  Ready,             // attached AND a PDP context is active
  SimNotReady,       // the card is present but NOT ready (PIN/PUK needed)
  NotRegistered,     // clear evidence of "not registered"
  AttachFailed,      // the packet domain could not be attached within the caps
  NoPdpDefined,      // no PDP context with an APN exists and none may be created
  ActivationFailed,  // the context exists but could not be activated
  CommandRejected,   // a state could not even be MEASURED (never "detached")
  BoundedRound,      // the hard wall-clock cap for the round was reached
  Desynced,          // the AT channel is out of sync; nothing further is sent
};

const char* outcomeText(Outcome o);

struct Plan {
  uint32_t commandTimeoutMs = 5000;  // per AT command
  uint8_t  retries = 1;              // ADDITIONAL attempts per plain command
  uint8_t  maxAttachTries = 2;       // AT+CGATT=1 attempts (hard cap)
  uint8_t  maxActivateTries = 2;     // AT+CGACT=1,<cid> attempts (hard cap)
  uint32_t pauseMs = 2000;           // wait between action attempts
  uint32_t maxRoundMs = 30000;       // HARD cap for the whole round
  // OPT-IN APN provisioning. nullptr/"" (the DEFAULT) means the APN is never
  // written: an existing context is used, and a missing one is reported.
  const char* apn = nullptr;
  bool allowPdpDefine = false;
};

struct Result {
  bool ready = false;
  Outcome outcome = Outcome::NotAttempted;
  Stage failedStage = Stage::None;
  std::string reason;          // short, coordinate-free, APN-value-free

  bool simReady = false;
  bool registered = false;
  bool registrationKnown = false;  // false = the state could not be MEASURED
  bool attached = false;
  bool pdpActive = false;
  bool apnDefined = false;
  int cid = -1;                // the context used, -1 = none known

  uint8_t attachTries = 0;     // AT+CGATT=1 commands actually sent
  uint8_t activateTries = 0;   // AT+CGACT=1,<cid> commands actually sent
  uint8_t apnWrites = 0;       // AT+CGDCONT writes (0 unless explicitly enabled)
  bool desynced = false;
  uint32_t elapsedMs = 0;
};

using StageFn = void (*)(void* ctx, const char* stage);

// Runs ONE bounded recovery round. Never throws, never loops forever, never
// power-cycles the modem.
Result run(AtClient& at, at::NowFn now, at::DelayFn delay, const Plan& plan,
           StageFn onStage = nullptr, void* ctx = nullptr);

}  // namespace netrecovery
