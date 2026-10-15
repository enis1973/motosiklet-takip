#pragma once

#include <string>

#include "at_client.h"
#include "parsers.h"

// ---------------------------------------------------------------------------
// Diagnostics-only first release.
//
// It READ-ONLY inspects: modem AT link, modem/firmware info, IMEI (AT+CGSN),
// SIM status, network registration/signal, packet-data/PDP context state and
// GNSS.
//
// The packet-data stage is the first, READ-ONLY part of the IoT-SIM packet
// diagnosis: it only QUERIES AT+CGATT?, AT+CGDCONT?, AT+CGACT? and (if the
// build supports it) AT+CNACT?. It never writes/changes the APN, never
// activates/deactivates a context and never opens a ping/DNS/HTTP/MQTT/Traccar
// connection. Only the context id, the PDP type, whether an APN is defined and
// the attached/active state are reported; APN values and assigned IP addresses
// are masked. A command that returns ERROR (for example an unsupported
// AT+CNACT?) is reported as UNKNOWN -- never as a false PASS.
//
// When (and only when) the modem is attached AND a PDP context is active, a
// small BOUNDED HTTP transport check runs: AT+HTTPINIT, AT+HTTPPARA="URL",
// AT+HTTPACTION=0 for a single GET to a fixed URL, then AT+HTTPTERM on every
// path. The HTTP response body is not read from the modem or printed by the
// ESP32, and no IMEI/coordinates/APN/device data is sent: only the HTTP status
// code and the response LENGTH are measured. A valid
// HTTP status (100..599) is transport PASS; a rejected/unsupported command is
// UNKNOWN; a timeout or a failed request is reported honestly, never as a PASS.
//
// A further READ-ONLY antenna/signal stage QUERIES AT+CVAUXS?, AT+CVAUXV?,
// AT+CGNSSMODE?, AT+CGNSSNMEA? and AT+CGPSNMEARATE?, and EXTENDS the bounded
// NMEA/GSV listen with signal strength (max/average C/N0
// and how many satellites actually carry a signal) plus per-constellation
// satellite counts. This separates "in view" from "usable" -- the reason a
// receiver can see many satellites yet use none. It writes NOTHING (no
// AT+CVAUXS=/AT+CVAUXV=/AT+CGNSSMODE=, no cold/warm/hot reset) and stores no
// coordinates. An unsupported/ERROR query is UNKNOWN -- never a false PASS.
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

  // Per-stage measurement tracking. Together with parsers::resolveCheckOutcome()
  // this guarantees that a LATER desynchronisation never downgrades a check that
  // was already measured to SKIP. `measured` = the stage was reached; `completed`
  // = it finished while the channel was still in sync.
  bool modem_info_measured = false;
  bool modem_info_completed = false;
  bool imei_measured = false;
  bool imei_completed = false;
  bool sim_measured = false;
  bool sim_completed = false;
  bool network_measured = false;
  bool network_completed = false;
  bool gnss_power_state_measured = false;
  bool gnss_power_measured = false;
  bool gnss_portswitch_measured = false;
  bool cgpsinfo_measured = false;
  bool cgnssinfo_measured = false;
  bool nmea_stream_measured = false;
  bool gnss_search_reached = false;

  // GNSS -------------------------------------------------------------------
  // Tri-state throughout: a rejected/errored command is UNKNOWN support, never
  // "unsupported". AT+CGNSSPWR, AT+CGPSINFO, AT+CGNSSINFO and AT+CGNSSTST are
  // kept apart on purpose (the CGPSINFO/CGNSSINFO names are easy to confuse).
  Tri gnss_power_state = Tri::Unknown;  // AT+CGNSSPWR?   (power state)
  Tri gnss_power = Tri::Unknown;        // AT+CGNSSPWR=1  (power-on command)

  // GNSS readiness (bounded ready flow). "Command accepted" and "engine ready"
  // are kept STRICTLY apart: a terminal OK on AT+CGNSSPWR=1 is NOT readiness --
  // only the "+CGNSSPWR: READY!" URC or a well-formed CGPSINFO/CGNSSINFO answer
  // is. These four facts are reported separately in the summary.
  bool gnss_power_cmd_accepted = false;   // AT+CGNSSPWR=1 returned a terminal OK
  Tri  gnss_engine_ready = Tri::Unknown;  // readiness confirmed (URC / fix answer)
  bool gnss_ready_urc_seen = false;       // "+CGNSSPWR: READY!" observed
  bool gnss_ready_via_wellformed = false; // readiness inferred from a fix answer
  bool gnss_recovery_used = false;        // the ONE controlled power-cycle ran
  bool gnss_nmea_skipped = false;         // NMEA + fix search skipped (not ready)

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
  bool nmea_saw_gsa = false;  // a GSA (fix type + DOP) sentence was seen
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

  // Packet data / PDP context (READ-ONLY) -----------------------------------
  // AT+CGATT? -- attachment to the packet data network (separate from, and more
  // specific than, the registration state above).
  bool pd_attached_queried = false;
  Tri pd_attached = Tri::Unknown;

  // AT+CGDCONT? -- defined PDP contexts. Only the context id, the PDP type and
  // whether a non-empty APN is defined are kept; the APN VALUE is never stored.
  bool pd_cgdcont_queried = false;
  int pd_cgdcont_contexts = 0;
  std::string pd_cgdcont_summary;  // "cid=<id> pdp=<type> apn=present|absent"

  // AT+CGACT? -- PDP context activation. Only id + active/inactive are kept.
  bool pd_cgact_queried = false;
  int pd_cgact_active = 0;
  int pd_cgact_total = 0;
  std::string pd_cgact_summary;

  // AT+CNACT? -- optional data-context state. A rejected command (ERROR) leaves
  // support/state UNKNOWN -- never a false PASS and never "inactive".
  bool pd_cnact_queried = false;
  bool pd_cnact_supported = false;
  Tri pd_cnact_active = Tri::Unknown;
  std::string pd_cnact_summary;

  // Internet transport (READ-ONLY HTTP status) ------------------------------
  // Runs ONLY when AT+CGATT? is attached AND at least one PDP context is active.
  bool http_ran = false;       // preconditions met and the check started
  bool http_skipped = false;   // preconditions not met -> not measured
  bool http_supported = true;  // false when AT+HTTPINIT / AT+HTTPPARA is rejected
  Tri http_transport = Tri::Unknown;  // Yes = a valid HTTP status was received
  int http_status = -1;        // HTTP status code (0 = request failed)
  int http_datalen = -1;       // response body length in bytes (not read here)
  std::string http_reason;     // explanation for non-Pass outcomes

  // GNSS antenna / signal (READ-ONLY) ---------------------------------------
  // Read-only antenna/config queries; NO write command is ever sent.
  Tri ant_supply = Tri::Unknown;  // AT+CVAUXS? (active-antenna aux supply)
  bool ant_supply_measured = false;
  int ant_voltage_mv = -1;        // AT+CVAUXV? in mV, -1 = not measured
  bool ant_voltage_measured = false;
  int gnss_mode = -1;             // AT+CGNSSMODE? raw value, -1 = not measured
  bool gnss_mode_measured = false;
  std::string gnss_nmea;          // AT+CGNSSNMEA? active list (raw text)
  bool gnss_nmea_measured = false;
  int gnss_nmea_rate = -1;        // AT+CGPSNMEARATE? raw value
  bool gnss_nmea_rate_measured = false;

  // GNSS signal strength from the bounded GSV listen (no coordinates kept).
  bool nmea_signal_data = false;  // any GSV satellite reported C/N0 > 0
  int nmea_sats_with_signal = 0;  // GSV entries with C/N0 > 0
  int nmea_max_snr = -1;          // dBHz, -1 = not measured
  int nmea_avg_snr = -1;          // dBHz, -1 = not measured

  // CGNSSINFO vs NMEA GGA/GSA DOP comparison (SAME session; values are NEVER
  // averaged). `cmp_gap_ms` is the MONOTONIC gap between the AT+CGNSSINFO query
  // and the NMEA listen window; GSA carries no time-of-day, so no identical-epoch
  // claim is made.
  int dop_cmp_rounds = 0;       // comparisons actually taken (goal >= 3)
  int dop_cmp_agree = 0;        // rounds where the FIRST GSA agreed with CGNSSINFO
  double cmp_gga_hdop = -1.0;   // last GGA HDOP (-1 = not reported)
  uint32_t cmp_gap_ms = 0;      // last monotonic gap (ms)
  bool nmea_gps_in_view_valid = false;
  int nmea_gps_in_view = -1;
  bool nmea_glonass_in_view_valid = false;
  int nmea_glonass_in_view = -1;
  bool nmea_beidou_in_view_valid = false;
  int nmea_beidou_in_view = -1;
  bool nmea_galileo_in_view_valid = false;
  int nmea_galileo_in_view = -1;
};

// Runs the full diagnostic sequence once. Bounded: it always returns.
void runAll(AtClient& at, Report& report);

// Prints the human-readable PASS/FAIL/SKIP/UNKNOWN summary and next steps.
void printSummary(const Report& report);

}  // namespace diag
