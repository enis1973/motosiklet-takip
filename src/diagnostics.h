#pragma once

#include <Arduino.h>

#include "at_client.h"

// ---------------------------------------------------------------------------
// Diagnostics-only first release.
//
// It READ-ONLY inspects: modem AT link, modem/firmware info, IMEI (AT+CGSN),
// SIM status, network registration/signal and GNSS (if the module supports it).
//
// It explicitly does NOT: write/clone the IMEI, send HTTP/Traccar data,
// switch relays, stop an engine, or expose an interactive AT console.
// ---------------------------------------------------------------------------

namespace diag {

// Result flags used for the final PASS/FAIL summary.
struct Report {
  bool at_ok = false;
  bool modem_info_ok = false;
  bool imei_ok = false;
  bool sim_ok = false;
  bool sim_pin_required = false;
  bool gnss_supported = false;
  bool gnss_fix = false;
};

// Runs the full diagnostic sequence once. Bounded: it always returns.
void runAll(AtClient& at, Report& report);

// Prints the human-readable PASS/FAIL summary and next steps.
void printSummary(const Report& report);

}  // namespace diag
