#pragma once

#include <string>

#include "at_client.h"
#include "parsers.h"

// ---------------------------------------------------------------------------
// Diagnostics-only first release.
//
// It READ-ONLY inspects: modem AT link, modem/firmware info, IMEI (AT+CGSN),
// SIM status, network registration/signal and GNSS (if the module supports it).
//
// It explicitly does NOT: write/clone the IMEI, send HTTP/Traccar data,
// switch relays, stop an engine, or expose an interactive AT console.
//
// Honesty rules encoded here:
//   * A successful AT query is NOT the same as a successful network
//     registration: the two are reported separately.
//   * A GNSS command error is reported as ERROR/UNCERTAIN, never silently
//     turned into "GNSS is not supported".
//   * Checks that were never performed are reported as SKIP, not as FAIL.
// ---------------------------------------------------------------------------

namespace diag {

// Three-state result: "we could not tell" is a first-class outcome.
enum class Tri { Unknown, Yes, No };

// Summary outcome, including the "not measured" cases.
enum class Outcome { Pass, Fail, Skip, Unknown };

// Result flags used for the final PASS/FAIL summary.
struct Report {
  bool at_ok = false;
  bool modem_info_ok = false;
  bool imei_ok = false;
  bool sim_ok = false;
  bool sim_pin_required = false;

  // Set when the AT channel latched "desynchronised" (a command ended in a
  // timeout or an oversized response). From that point on nothing else was
  // measured, so the remaining checks must be reported as SKIP -- never as a
  // FAIL (nothing failed) and never as a PASS that a late answer could fake.
  bool at_desynced = false;

  // GNSS -------------------------------------------------------------------
  // Tri-state on purpose: a rejected/errored AT+CGNSSPWR is UNKNOWN support,
  // not "unsupported".
  Tri gnss_power = Tri::Unknown;
  Tri gnss_fix = Tri::Unknown;
  std::string gnss_fix_reason;

  // Network ----------------------------------------------------------------
  bool reg_queried = false;  // at least one registration query reported a status
  parsers::Registration creg;   // AT+CREG?  (circuit switched)
  parsers::Registration cgreg;  // AT+CGREG? (packet switched)
  parsers::Registration cereg;  // AT+CEREG? (EPS)

  bool cops_queried = false;
  std::string cops;  // operator text as reported

  bool signal_queried = false;
  parsers::Signal signal;

  // A real registration success (home or roaming) in ANY of the three domains.
  bool any_registered() const {
    return creg.registered() || cgreg.registered() || cereg.registered();
  }

  // True when at least one registration answer carried a numeric <stat>.
  bool any_registration_parsed() const {
    return (creg.present && creg.parsed) || (cgreg.present && cgreg.parsed) ||
           (cereg.present && cereg.parsed);
  }
};

// Runs the full diagnostic sequence once. Bounded: it always returns.
void runAll(AtClient& at, Report& report);

// Prints the human-readable PASS/FAIL/SKIP/UNKNOWN summary and next steps.
void printSummary(const Report& report);

}  // namespace diag
