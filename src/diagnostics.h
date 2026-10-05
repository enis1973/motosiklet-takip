#pragma once

#include <string>

#include "at_client.h"
#include "parsers.h"

// ---------------------------------------------------------------------------
// Diagnostics-only first release.
//
// It READ-ONLY inspects: modem AT link, modem/firmware info, IMEI (AT+CGSN),
// SIM status, network registration/signal and GNSS.
//
// The GNSS part is a BOUNDED investigation that separates a QUERY/software
// problem from a SATELLITE-signal problem: it reads the GNSS power state
// (AT+CGNSSPWR?), powers on if needed (AT+CGNSSPWR=1), queries BOTH
// AT+CGPSINFO and AT+CGNSSINFO (reported separately -- the two names are easy
// to confuse), then listens to raw NMEA (AT+CGNSSTST=1) for at most
// appcfg::GNSS_NMEA_LISTEN_MS. AT+CGNSSTST=0 is ALWAYS sent afterwards, on
// every exit and error path, to stop the stream. No position coordinate is ever
// logged: only fix status and satellite counts are kept.
//
// If there is still no fix, GNSS is left powered on and both commands are
// re-queried in a long, STRICTLY bounded search: at most GNSS_FIX_MAX_ROUNDS
// rounds, about GNSS_FIX_ROUND_INTERVAL_MS apart, and never past GNSS power-on
// + GNSS_FIX_RETRY_BUDGET_MS (10 min). The loop checks a definite millis()
// deadline before every round, so it can never run forever. The result of that
// search is shown explicitly in the summary.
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
  // Tri-state throughout: a rejected/errored command is UNKNOWN support, never
  // "unsupported". AT+CGNSSPWR, AT+CGPSINFO, AT+CGNSSINFO and AT+CGNSSTST are
  // kept apart on purpose (the CGPSINFO/CGNSSINFO names are easy to confuse).
  Tri gnss_power_state = Tri::Unknown;  // AT+CGNSSPWR?   (power state)
  Tri gnss_power = Tri::Unknown;        // AT+CGNSSPWR=1  (power-on command)

  // AT+CGNSSPORTSWITCH=0,1 -- route NMEA to the UART the ESP32 is on. A
  // rejected/unsupported command is UNKNOWN (never a false PASS), and the
  // sequence continues safely.
  bool gnss_portswitch_supported = false;
  Tri gnss_portswitch = Tri::Unknown;

  // AT+CGPSINFO -- "query answered" and "fix present" are separate statements.
  bool cgpsinfo_supported = false;
  Tri cgpsinfo_fix = Tri::Unknown;
  std::string cgpsinfo_reason;

  // AT+CGNSSINFO -- a DIFFERENT command, reported on its own line too.
  bool cgnssinfo_supported = false;
  Tri cgnssinfo_fix = Tri::Unknown;
  std::string cgnssinfo_reason;

  // Raw NMEA stream (AT+CGNSSTST). No coordinates are retained.
  Tri nmea_stream = Tri::Unknown;  // did any recognised sentence arrive?
  bool nmea_saw_gga = false;
  bool nmea_saw_gsv = false;
  bool nmea_saw_rmc = false;
  int nmea_satellites_in_view = -1;  // -1 = not reported
  int nmea_satellites_used = -1;     // -1 = not reported
  Tri nmea_fix = Tri::Unknown;

  // Long-running, strictly bounded fix search (only runs when no fix was found
  // after the bounded NMEA listen). It shares ONE absolute deadline measured
  // from the moment GNSS was powered on: appcfg::GNSS_FIX_RETRY_BUDGET_MS
  // (10 min). Both AT+CGPSINFO and AT+CGNSSINFO are re-queried about every
  // appcfg::GNSS_FIX_ROUND_INTERVAL_MS, at most appcfg::GNSS_FIX_MAX_ROUNDS
  // times, so it can never run forever.
  bool gnss_search_ran = false;  // the bounded re-query loop actually executed
  int gnss_retry_rounds = 0;     // rounds actually performed (0 when not needed)
  Tri gnss_search_fix = Tri::Unknown;       // Yes when a fix appeared in the search
  uint32_t gnss_search_elapsed_ms = 0;      // time from GNSS power-on when it ended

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
