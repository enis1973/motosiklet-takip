#include "diagnostics.h"

#include <Arduino.h>

#include <string>

#include "config.h"
#include "logger.h"
#include "parsers.h"

namespace diag {
namespace {

using parsers::GnssResult;
using parsers::Registration;
using parsers::Signal;

// ===========================================================================
// Output helpers
//
// EVERY raw modem line passes through redact() before it is printed, so an
// IMEI-like digit run can never leak through ANY log path (ATI, AT+COPS?,
// error dumps, ...), not just through the dedicated IMEI section.
// ===========================================================================

std::string redact(const std::string& text) {
  // Two independent redactions: IMEI-like digit runs, then dotted-quad IPv4
  // addresses (which the digit-run rule alone would not cover). This protects
  // EVERY log path, including a raw AT+CNACT? line that carries an assigned IP.
  return parsers::redactIpAddresses(parsers::redactLongDigitRuns(text));
}

void printLines(const std::string& response, const char* indent = "    ") {
  size_t start = 0;
  const size_t len = response.size();
  while (start < len) {
    size_t end = response.find('\n', start);
    if (end == std::string::npos) {
      end = len;
    }
    const std::string line = parsers::trim(response.substr(start, end - start));
    if (!line.empty()) {
      Serial.print(indent);
      Serial.println(redact(line).c_str());
    }
    start = end + 1;
  }
}

// Print "  <prefix> (status): <error>" using the machine-readable status.
void printFailure(const char* indent, const AtClient& at) {
  Serial.print(indent);
  Serial.print(F("("));
  Serial.print(at::statusText(at.lastStatus()));
  Serial.print(F("): "));
  Serial.println(redact(at.lastError()).c_str());
}

// Called after every phase. When the AT channel latched "desynchronised" (an
// exchange ended in a timeout or an oversized response), NO further command is
// sent: the remaining checks were never measured, so they are reported as SKIP
// (never as FAIL) and the user is told to restart the device. A quiet line is
// deliberately NOT treated as proof that the channel is back in sync.
bool channelLostSync(AtClient& at, Report& report) {
  if (!at.desynchronized()) {
    return false;
  }

  report.at_desynced = true;
  logger::section("AT CHANNEL DESYNCHRONISED");
  logger::note("A command ended with a timeout or an oversized/truncated response,");
  logger::note("so the channel is treated as OUT OF SYNC:");
  logger::note("- the automatic retry was stopped (a retry could pick up the late answer);");
  logger::note("- every following command is blocked, so a stale OK can never become a PASS;");
  logger::note("- a quiet line is NOT proof of synchronisation, so silence is not enough.");
  logger::note("ACTION REQUIRED: restart (power-cycle) the device, then run the diagnostics");
  logger::note("again -- the remaining checks are reported as SKIP.");
  return true;
}

bool equalsIgnoreCaseAscii(const std::string& a, const char* b) {
  size_t i = 0;
  for (; i < a.size() && b[i] != '\0'; ++i) {
    char ca = a[i];
    char cb = b[i];
    if (ca >= 'a' && ca <= 'z') {
      ca = static_cast<char>(ca - 'a' + 'A');
    }
    if (cb >= 'a' && cb <= 'z') {
      cb = static_cast<char>(cb - 'a' + 'A');
    }
    if (ca != cb) {
      return false;
    }
  }
  return i == a.size() && b[i] == '\0';
}

// ===========================================================================
// 1) Modem AT link
// ===========================================================================
bool runAtHandshake(AtClient& at) {
  logger::section("1) Modem AT communication");
  std::string response;
  for (uint8_t attempt = 1; attempt <= appcfg::MODEM_WAKEUP_TRIES; ++attempt) {
    Serial.print(F("  Attempt "));
    Serial.print(attempt);
    Serial.print('/');
    Serial.print(appcfg::MODEM_WAKEUP_TRIES);
    Serial.println(F(": sending \"AT\" ..."));

    if (at.send("AT", response, appcfg::AT_TIMEOUT_SHORT_MS, 0)) {
      Serial.println(F("  Modem replied with OK."));
      // Turn command echo off for clean parsing (fixed, hard-coded init command;
      // this is not a user console).
      std::string echo;
      at.send("ATE0", echo, appcfg::AT_TIMEOUT_SHORT_MS, 1);
      return true;
    }

    Serial.print(F("  no OK "));
    printFailure("", at);
    if (at.lastStatus() == at::Status::BusyLine) {
      logger::note("The AT line never went quiet; a delayed/unsolicited response is");
      logger::note("still pending, so no answer can be trusted right now.");
    }
    // Timeout / oversized response: the channel may be out of sync, so do NOT send
    // another wake-up "AT" -- it could read the previous answer as its own result.
    if (at.desynchronized()) {
      break;
    }
    if (attempt < appcfg::MODEM_WAKEUP_TRIES) {
      delay(appcfg::MODEM_WAKEUP_DELAY_MS);
    }
  }

  Serial.println(F("  No AT reply from the modem."));
  logger::note("Check that the \"4G\" DIP switch on the back is ON, then repower the board.");
  logger::note("Check the LTE antenna and a stable power supply (Type-C).");
  logger::note("Check on-board wiring: modem UART is GPIO17/GPIO18 (see docs).");
  return false;
}

// ===========================================================================
// 2) Modem / firmware information
// ===========================================================================
bool runModemInfo(AtClient& at) {
  logger::section("2) Modem / firmware information");

  struct Item {
    const char* command;
    const char* label;
  };
  static const Item items[] = {
      {"ATI", "module identification"},
      {"AT+CGMI", "manufacturer"},
      {"AT+CGMM", "model"},
      {"AT+CGMR", "firmware revision"},
  };

  bool anyOk = false;
  for (const Item& item : items) {
    std::string response;
    Serial.print(F("  > "));
    Serial.print(item.command);
    Serial.print(F("  ("));
    Serial.print(item.label);
    Serial.println(F(")"));

    if (at.send(item.command, response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
      printLines(response);  // redacted
      anyOk = true;
    } else {
      Serial.print(F("    failed "));
      printFailure("", at);
      if (!response.empty()) {
        printLines(response);
      }
    }
  }

  if (!anyOk) {
    logger::note("No modem identity could be read (ATI/CGMI/CGMM/CGMR).");
  } else {
    logger::note("These raw replies are redacted: IMEI-like digit runs are masked here too.");
  }
  return anyOk;
}

// ===========================================================================
// 3) IMEI (read-only, AT+CGSN only -- no write command is ever issued)
// ===========================================================================
bool runImei(AtClient& at) {
  logger::section("3) IMEI (read-only, AT+CGSN)");
  std::string response;

  if (!at.send("AT+CGSN", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    Serial.print(F("  Failed "));
    printFailure("", at);
    // Deliberately NO printLines() here: a failed AT+CGSN response can contain
    // a partial/complete IMEI, and there is no safe default log path for it.
    logger::note("Raw AT+CGSN output is suppressed (it may contain an IMEI).");
    return false;
  }

  std::string imei;
  if (!parsers::extractImei(response, imei)) {
    // Also suppressed on parse failure -- same privacy reason.
    logger::note("No valid IMEI in the AT+CGSN response.");
    logger::note("Expected the documented format: exactly 15 digits on one line.");
    logger::note("Raw response suppressed for privacy (it may hold a partial IMEI).");
    return false;
  }

  Serial.print(F("  IMEI: "));
  Serial.println(appcfg::REVEAL_IMEI_IN_LOG ? imei.c_str()
                                            : parsers::maskIdentifier(imei).c_str());
  if (!appcfg::REVEAL_IMEI_IN_LOG) {
    logger::note("IMEI masked on purpose (set appcfg::REVEAL_IMEI_IN_LOG only for a local session).");
  }
  logger::note("Read-only: the firmware never writes/changes the IMEI (AT+SIMEI is not used).");
  return true;
}

// ===========================================================================
// 4) SIM status
// ===========================================================================
void runSim(AtClient& at, Report& report) {
  logger::section("4) SIM status (AT+CPIN?)");
  std::string response;

  if (!at.send("AT+CPIN?", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    if (response.find("+CME ERROR: 10") != std::string::npos) {
      logger::note("CME ERROR 10: SIM not inserted.");
    } else if (response.find("+CME ERROR: 13") != std::string::npos) {
      logger::note("CME ERROR 13: SIM failure.");
    } else if (!response.empty()) {
      logger::note("Modem answered with an error:");
      printLines(response);
    } else {
      Serial.print(F("  No answer "));
      printFailure("", at);
    }
    report.sim_ok = false;
    return;
  }

  std::string line;
  if (!parsers::findLine(response, "+CPIN:", line)) {
    logger::note("No +CPIN: line in the answer:");
    printLines(response);
    report.sim_ok = false;
    return;
  }

  const size_t colon = line.find(':');
  const std::string state =
      (colon == std::string::npos) ? std::string() : parsers::trim(line.substr(colon + 1));

  Serial.print(F("  State: "));
  Serial.println(state.c_str());

  if (equalsIgnoreCaseAscii(state, "READY")) {
    report.sim_ok = true;
    logger::note("SIM ready, no PIN lock.");
  } else if (state.find("SIM PIN") != std::string::npos) {
    report.sim_pin_required = true;
    report.sim_ok = false;
    logger::note("SIM PIN is required. The firmware will NOT try any PIN (by design).");
    logger::note("Unlock the SIM on a phone/PC first, or remove the PIN with the carrier.");
  } else if (state.find("SIM PUK") != std::string::npos) {
    report.sim_ok = false;
    logger::note("SIM is blocked (PUK required). Unblock it on a phone first.");
  } else {
    report.sim_ok = false;
    logger::note("SIM not ready. Check that a valid SIM is inserted.");
  }
}

// ===========================================================================
// 5) Network registration and signal
// ===========================================================================

// Query one registration command and parse its answer FIELD BY FIELD.
// A successful query that reports no/!numeric status stays "UNKNOWN".
Registration queryRegistration(AtClient& at,
                               const char* command,
                               const char* token,
                               const char* label) {
  Registration reg;
  std::string response;

  Serial.print(F("  > "));
  Serial.print(command);
  Serial.print(F("  ("));
  Serial.print(label);
  Serial.println(F(")"));

  if (!at.send(command, response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    Serial.print(F("    query failed "));
    printFailure("", at);
    if (!response.empty()) {
      printLines(response);
    }
    // Query failure is NOT "not registered": the status is simply unknown.
    return reg;
  }

  if (!parsers::parseRegistration(response, token, reg) || !reg.present) {
    logger::note("Query OK but no registration status line was reported -> UNKNOWN.");
    return reg;
  }

  if (!reg.parsed) {
    Serial.print(F("    could not parse the status ("));
    Serial.print(reg.detail.c_str());
    Serial.println(F(") -> registration UNKNOWN."));
    return reg;
  }

  Serial.print(F("    stat="));
  Serial.print(reg.stat);
  Serial.print(F("  ->  "));
  Serial.println(parsers::regStateText(reg.state));

  if (reg.ci >= 0) {
    Serial.print(F("    tac="));
    Serial.print(reg.tac);
    Serial.print(F("  ci="));
    Serial.println(reg.ci);
  }
  return reg;
}

void reportSignal(const Signal& signal) {
  if (!signal.present) {
    logger::note("No +CSQ: line in the answer -> signal level UNKNOWN.");
    return;
  }
  if (!signal.parsed) {
    logger::note("+CSQ: line present but the RSSI field was not numeric -> signal UNKNOWN.");
    return;
  }
  if (signal.unknown) {
    // Requirement: CSQ 99 is "signal unknown", NOT "not attached".
    logger::note("RSSI 99 -> signal level UNKNOWN.");
    logger::note("On its own this says nothing about network attachment;");
    logger::note("the registration result above is the authoritative answer.");
    return;
  }
  Serial.print(F("    RSSI: "));
  Serial.print(signal.rssi);
  Serial.print(F("/31  (~"));
  Serial.print(signal.dbm);
  Serial.println(F(" dBm)"));
}

void runNetwork(AtClient& at, Report& report) {
  logger::section("5) Network registration and signal");

  report.creg = queryRegistration(at, "AT+CREG?", "+CREG:", "circuit-switched (CS)");
  report.cgreg = queryRegistration(at, "AT+CGREG?", "+CGREG:", "packet-switched (PS)");
  report.cereg = queryRegistration(at, "AT+CEREG?", "+CEREG:", "EPS");

  report.reg_queried = report.any_registration_parsed();
  if (!report.reg_queried) {
    logger::note("None of CREG/CGREG/CEREG produced a numeric status -> registration UNKNOWN.");
  } else if (!report.any_registered()) {
    logger::note("Registration was queried successfully but the modem is NOT registered.");
    logger::note("Query success and registration success are different things.");
  }

  // --- Operator -----------------------------------------------------------
  std::string response;
  Serial.println(F("  > AT+COPS?  (operator)"));
  if (at.send("AT+COPS?", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    std::string line;
    if (parsers::findLine(response, "+COPS:", line)) {
      const size_t colon = line.find(':');
      report.cops = (colon == std::string::npos)
                        ? std::string()
                        : parsers::trim(line.substr(colon + 1));
      report.cops_queried = true;
      Serial.print(F("    operator: "));
      Serial.println(redact(report.cops).c_str());
    } else {
      logger::note("Query OK but no +COPS: line was reported -> operator UNKNOWN.");
    }
  } else {
    Serial.print(F("    query failed "));
    printFailure("", at);
  }

  // --- Signal -------------------------------------------------------------
  Serial.println(F("  > AT+CSQ  (signal quality)"));
  if (at.send("AT+CSQ", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    report.signal_queried = parsers::parseCsq(response, report.signal);
    reportSignal(report.signal);
  } else {
    Serial.print(F("    query failed "));
    printFailure("", at);
  }
}

// ===========================================================================
// 6) GNSS (integrated in the A7670E, AT controlled)
//
// Bounded investigation that separates a QUERY/software problem from a
// SATELLITE-signal problem. It routes NMEA to this UART
// (AT+CGNSSPORTSWITCH=0,1), queries AT+CGPSINFO and AT+CGNSSINFO separately,
// listens to NMEA (AT+CGNSSTST) for a bounded window, then -- if still no fix --
// re-queries both commands in a bounded loop (<= 20 rounds, <= 10 min). No
// position coordinate is ever printed; the NMEA stream is stopped
// (AT+CGNSSTST=0) and re-verified on every exit path.
// ===========================================================================

// "+CGNSSPWR: <pwr>,<...>" where the FIRST field is the power state (0 = off,
// 1 = on). The field rules live in parsers::parseGnssPowerState() so they are
// exercised by the host tests; a missing/invalid answer is UNKNOWN -- never a
// guessed power state.

struct NmeaContext {
  parsers::NmeaSummary summary;
  bool sawAnyLine = false;
};

void nmeaOnLine(void* context, const std::string& line) {
  NmeaContext* ctx = static_cast<NmeaContext*>(context);
  ctx->sawAnyLine = true;
  parsers::parseNmeaLine(line, ctx->summary);
}

const char* shortYesNo(bool value) { return value ? "yes" : "no"; }

const char* triText(Tri value) {
  switch (value) {
    case Tri::Yes:
      return "yes";
    case Tri::No:
      return "no";
    case Tri::Unknown:
      return "unknown";
  }
  return "unknown";
}

// Stops the NMEA stream. Uses sendWhileBusy() because the line is busy by
// design while the stream is on; the normal silence guard would refuse. Safe to
// call more than once (a second AT+CGNSSTST=0 is harmless). Returns true when
// the stop was confirmed with a terminal OK.
bool stopNmeaStream(AtClient& at) {
  if (at.desynchronized()) {
    logger::note("Could not stop the NMEA stream: the AT channel lost synchronisation.");
    logger::note("Restart (power-cycle) the device to be safe.");
    return false;
  }
  Serial.println(F("  > AT+CGNSSTST=0  (stop NMEA output)"));
  std::string stopResponse;
  if (at.sendWhileBusy("AT+CGNSSTST=0", stopResponse, appcfg::AT_TIMEOUT_CMD_MS)) {
    Serial.println(F("    NMEA output stopped."));
    return true;
  }
  Serial.print(F("    stop command could not be confirmed "));
  printFailure("", at);
  logger::note("If NMEA output stays on, restart (power-cycle) the device.");
  return false;
}

// Query AT+CGPSINFO once, update the report and print the outcome. Returns the
// tri-state fix result (also stored in the report). "Query answered" and "fix
// present" remain separate statements.
Tri queryCgpsInfo(AtClient& at, Report& report, bool* wellFormed = nullptr) {
  report.cgpsinfo_measured = true;
  if (wellFormed != nullptr) {
    *wellFormed = false;
  }
  Serial.println(F("  > AT+CGPSINFO  (GPS fix query)"));
  std::string response;
  if (at.send("AT+CGPSINFO", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    report.cgpsinfo_supported = true;
    parsers::GnssFix fix;
    const GnssResult result = parsers::parseCgpsInfo(response, fix);
    switch (result) {
      case GnssResult::Ok:
        report.cgpsinfo_fix = Tri::Yes;
        report.cgpsinfo_reason.clear();
        if (wellFormed != nullptr) {
          *wellFormed = true;  // a valid, well-formed fix answer
        }
        Serial.println(F("    -> FIX (validated; coordinates masked)"));
        break;
      case GnssResult::NoFix:
        report.cgpsinfo_fix = Tri::No;
        report.cgpsinfo_reason = "no fix yet (well-formed, empty fields)";
        if (wellFormed != nullptr) {
          *wellFormed = true;  // well-formed all-empty answer -> engine is running
        }
        Serial.println(F("    -> no fix yet (well-formed, empty fields)"));
        break;
      case GnssResult::Malformed:
        report.cgpsinfo_fix = Tri::No;
        report.cgpsinfo_reason = "malformed +CGPSINFO data (" + fix.reason + ")";
        Serial.print(F("    -> MALFORMED data, not a fix ("));
        Serial.print(fix.reason.c_str());
        Serial.println(F(")"));
        break;
      case GnssResult::Missing:
        report.cgpsinfo_fix = Tri::Unknown;
        report.cgpsinfo_reason = "query OK but no +CGPSINFO line (support uncertain)";
        Serial.println(F("    query OK but no +CGPSINFO line -> support UNCERTAIN"));
        printLines(response);
        break;
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    report.cgpsinfo_fix = Tri::Unknown;
    report.cgpsinfo_reason = "AT+CGPSINFO rejected (support uncertain, NOT unsupported)";
    Serial.print(F("    rejected "));
    printFailure("", at);
    if (!response.empty()) {
      printLines(response);
    }
  } else {
    report.cgpsinfo_fix = Tri::Unknown;
    report.cgpsinfo_reason = "AT+CGPSINFO query did not complete";
    Serial.print(F("    query failed "));
    printFailure("", at);
  }
  return report.cgpsinfo_fix;
}

// Query AT+CGNSSINFO once (a DIFFERENT command). See queryCgpsInfo().
Tri queryCgnssInfo(AtClient& at, Report& report, bool* wellFormed = nullptr) {
  report.cgnssinfo_measured = true;
  if (wellFormed != nullptr) {
    *wellFormed = false;
  }
  Serial.println(F("  > AT+CGNSSINFO  (multi-constellation fix query)"));
  std::string response;
  if (at.send("AT+CGNSSINFO", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    report.cgnssinfo_supported = true;
    const parsers::CgnssInfo info = parsers::parseCgnssInfo(response);
    if (!info.present) {
      report.cgnssinfo_fix = Tri::Unknown;
      report.cgnssinfo_reason = "query OK but no +CGNSSINFO line (support uncertain)";
      Serial.println(F("    query OK but no +CGNSSINFO line -> support UNCERTAIN"));
      printLines(response);
    } else if (info.fix) {
      report.cgnssinfo_fix = Tri::Yes;
      report.cgnssinfo_reason.clear();
      if (wellFormed != nullptr) {
        *wellFormed = true;  // a valid, well-formed fix answer
      }
      Serial.println(F("    -> FIX (validated; coordinates masked)"));
    } else if (info.allEmpty) {
      report.cgnssinfo_fix = Tri::No;
      report.cgnssinfo_reason = "no fix yet (well-formed, empty fields)";
      if (wellFormed != nullptr) {
        *wellFormed = true;  // well-formed all-empty answer -> engine is running
      }
      Serial.println(F("    -> no fix yet (well-formed, empty fields)"));
    } else {
      report.cgnssinfo_fix = Tri::No;
      report.cgnssinfo_reason = info.reason;
      Serial.print(F("    -> payload present but no valid position ("));
      Serial.print(info.reason.c_str());
      Serial.println(F(")"));
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    report.cgnssinfo_fix = Tri::Unknown;
    report.cgnssinfo_reason =
        "AT+CGNSSINFO rejected (support uncertain, NOT unsupported)";
    Serial.print(F("    rejected "));
    printFailure("", at);
    if (!response.empty()) {
      printLines(response);
    }
  } else {
    report.cgnssinfo_fix = Tri::Unknown;
    report.cgnssinfo_reason = "AT+CGNSSINFO query did not complete";
    Serial.print(F("    query failed "));
    printFailure("", at);
  }
  return report.cgnssinfo_fix;
}

// Long-running, STRICTLY bounded GNSS fix search. Only called when no fix was
// found after the NMEA listen; GNSS is left POWERED ON.
//
// The whole search shares ONE absolute deadline measured from the moment GNSS
// was powered on (`gnssStartMs`): appcfg::GNSS_FIX_RETRY_BUDGET_MS (10 min).
// Both AT+CGPSINFO and AT+CGNSSINFO are re-queried about
// appcfg::GNSS_FIX_ROUND_INTERVAL_MS apart, at most appcfg::GNSS_FIX_MAX_ROUNDS
// times. BOTH the round cap AND the millis() deadline are enforced inside the
// loop, so it can never run forever. A validated fix from EITHER command ends
// the search early; an AT error is reported per round and the loop continues
// safely with the next round. Coordinates are never printed.
bool runGnssFixRetries(AtClient& at, Report& report, bool& nmeaStopConfirmed,
                       uint32_t gnssStartMs) {
  parsers::FixRetryPlan plan;
  plan.maxRounds = appcfg::GNSS_FIX_MAX_ROUNDS;
  plan.intervalMs = appcfg::GNSS_FIX_ROUND_INTERVAL_MS;
  plan.budgetMs = appcfg::GNSS_FIX_RETRY_BUDGET_MS;

  // Hard absolute end time: GNSS power-on + the full 10-minute search budget.
  const uint32_t deadlineMs = gnssStartMs + appcfg::GNSS_FIX_RETRY_BUDGET_MS;

  report.gnss_search_ran = true;

  logger::section(
      "6h) GNSS fix search (bounded: <= 20 rounds, <= 10 min from GNSS power-on)");
  Serial.print(F("  GNSS kept POWERED ON; re-querying both commands about every "));
  Serial.print(plan.intervalMs / 1000);
  Serial.println(F(" s (coordinates masked)."));
  Serial.print(F("  Hard deadline: "));
  Serial.print(appcfg::GNSS_FIX_RETRY_BUDGET_MS / 1000);
  Serial.println(F(" s from GNSS power-on."));

  bool fixed = false;

  for (uint8_t round = 1; round <= plan.maxRounds; ++round) {
    // Definite millis() end time: never start a new round at/after the deadline.
    if ((int32_t)(deadlineMs - millis()) <= 0) {
      Serial.println(F("    hard 10-minute deadline reached -> stopping the search."));
      break;
    }

    const uint32_t elapsed = (uint32_t)(millis() - gnssStartMs);
    Serial.print(F("  Round "));
    Serial.print(round);
    Serial.print('/');
    Serial.print(plan.maxRounds);
    Serial.print(F("  elapsed "));
    Serial.print(elapsed / 1000);
    Serial.println(F(" s"));

    const Tri cgps = queryCgpsInfo(at, report);
    if (at.desynchronized()) {
      return fixed;  // channel lost: caller reports SKIP / restart
    }
    const bool busyAfterCgps = (at.lastStatus() == at::Status::BusyLine);

    const Tri cgnss = queryCgnssInfo(at, report);
    if (at.desynchronized()) {
      return fixed;
    }
    const bool busyAfterCgnss = (at.lastStatus() == at::Status::BusyLine);

    // Per-round status: BOTH commands' supported + fix state.
    Serial.print(F("    AT+CGPSINFO  supported="));
    Serial.print(shortYesNo(report.cgpsinfo_supported));
    Serial.print(F("  fix="));
    Serial.print(triText(cgps));
    Serial.print(F("   AT+CGNSSINFO  supported="));
    Serial.print(shortYesNo(report.cgnssinfo_supported));
    Serial.print(F("  fix="));
    Serial.println(triText(cgnss));

    report.gnss_retry_rounds = round;
    report.gnss_search_elapsed_ms = (uint32_t)(millis() - gnssStartMs);

    if (cgps == Tri::Yes || cgnss == Tri::Yes) {
      fixed = true;
      report.gnss_search_fix = Tri::Yes;
      Serial.println(
          F("    -> valid FIX (coordinates masked) -> stopping the search early."));
      break;
    }
    Serial.println(F("    -> no fix yet (coordinates masked)."));

    // A busy line means NMEA might still be streaming: re-assert the stop.
    if (busyAfterCgps || busyAfterCgnss) {
      logger::note("A search query found the line busy; re-asserting AT+CGNSSTST=0.");
      nmeaStopConfirmed = stopNmeaStream(at);
      if (at.desynchronized()) {
        return fixed;
      }
    }

    uint32_t waitMs = 0;
    if (!parsers::planFixRetry(plan, round, (uint32_t)(millis() - gnssStartMs), waitMs)) {
      Serial.println(F("    round cap / 10-minute budget reached -> stop searching."));
      break;
    }
    Serial.print(F("    waiting "));
    Serial.print(waitMs / 1000);
    Serial.println(F(" s before the next round..."));
    delay(waitMs);
  }

  if (!fixed) {
    report.gnss_search_fix = Tri::Unknown;
  }
  report.gnss_search_elapsed_ms = (uint32_t)(millis() - gnssStartMs);
  return fixed;
}

// Print the per-constellation satellites-in-view gathered from GSV talkers.
void printConstellationCounts(const parsers::NmeaSummary& s) {
  Serial.print(F("    in view by constellation:"));
  bool any = false;
  if (s.gpsInViewValid) {
    Serial.print(F(" GPS="));
    Serial.print(s.gpsInView);
    any = true;
  }
  if (s.glonassInViewValid) {
    Serial.print(F(" GLONASS="));
    Serial.print(s.glonassInView);
    any = true;
  }
  if (s.beidouInViewValid) {
    Serial.print(F(" BeiDou="));
    Serial.print(s.beidouInView);
    any = true;
  }
  if (s.galileoInViewValid) {
    Serial.print(F(" Galileo="));
    Serial.print(s.galileoInView);
    any = true;
  }
  if (!any) {
    Serial.print(F(" (not reported)"));
  }
  Serial.println();
}

// ===========================================================================
// 6b2) GNSS antenna & signal (READ-ONLY)
//
// Answers "why does GNSS see many satellites but use none?" using READ-ONLY
// queries only:
//   AT+CVAUXS?       -- is the active-antenna auxiliary supply on?
//   AT+CVAUXV?       -- auxiliary supply voltage (mV)
//   AT+CGNSSMODE?    -- active constellation mode (reported as-is)
//   AT+CGNSSNMEA?    -- active NMEA sentences (reported as-is)
//   AT+CGPSNMEARATE? -- NMEA output rate (reported as-is)
//
// It WRITES NOTHING: AT+CVAUXS=..., AT+CVAUXV=..., AT+CGNSSMODE=... and
// cold/warm/hot resets are NEVER sent. Every wait is bounded and an unsupported
// (ERROR) command is reported as UNKNOWN -- never as a false PASS.
// ===========================================================================
void runGnssAntennaSignal(AtClient& at, Report& report) {
  logger::section("6b2) GNSS antenna & signal (READ-ONLY)");
  logger::note("Read-only: no value is written. AT+CVAUXS=.../AT+CVAUXV=.../");
  logger::note("AT+CGNSSMODE=... and cold/warm/hot resets are never sent.");

  std::string response;

  // --- AT+CVAUXS?: active-antenna auxiliary supply -------------------------
  Serial.println(F("  > AT+CVAUXS?  (active-antenna auxiliary supply state)"));
  if (at.send("AT+CVAUXS?", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    report.ant_supply_measured = true;
    switch (parsers::parseSwitchValue(response, "+CVAUXS:")) {
      case parsers::SwitchState::On:
        report.ant_supply = Tri::Yes;
        Serial.println(F("    auxiliary supply: ON."));
        break;
      case parsers::SwitchState::Off:
        report.ant_supply = Tri::No;
        Serial.println(F("    auxiliary supply: OFF."));
        break;
      case parsers::SwitchState::Unknown:
        report.ant_supply = Tri::Unknown;
        Serial.println(F("    answer present but not understood -> UNKNOWN."));
        break;
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    report.ant_supply = Tri::Unknown;
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("AT+CVAUXS? rejected -> supply state UNKNOWN (NOT 'off').");
  } else {
    report.ant_supply = Tri::Unknown;
    Serial.print(F("    query did not complete "));
    printFailure("", at);
  }

  if (at.desynchronized()) {
    return;
  }

  // --- AT+CVAUXV?: auxiliary supply voltage (mV) ---------------------------
  Serial.println(F("  > AT+CVAUXV?  (auxiliary supply voltage, mV)"));
  if (at.send("AT+CVAUXV?", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    const parsers::UrcInt v = parsers::parseUrcInt(response, "+CVAUXV:");
    if (v.parsed) {
      report.ant_voltage_measured = true;
      report.ant_voltage_mv = v.value;
      Serial.print(F("    voltage: "));
      Serial.print(v.value);
      Serial.println(F(" mV."));
    } else {
      Serial.println(F("    answer present but not numeric -> UNKNOWN."));
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("AT+CVAUXV? rejected -> voltage UNKNOWN.");
  } else {
    Serial.print(F("    query did not complete "));
    printFailure("", at);
  }

  if (at.desynchronized()) {
    return;
  }

  // --- AT+CGNSSMODE?: active constellation mode (raw) ----------------------
  Serial.println(F("  > AT+CGNSSMODE?  (active GNSS constellation mode, raw)"));
  if (at.send("AT+CGNSSMODE?", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    const parsers::UrcInt m = parsers::parseUrcInt(response, "+CGNSSMODE:");
    if (m.parsed) {
      report.gnss_mode_measured = true;
      report.gnss_mode = m.value;
      Serial.print(F("    mode value: "));
      Serial.println(m.value);
      logger::note("Reported as-is: this is a firmware-specific mask, so no");
      logger::note("constellation bits are guessed here.");
    } else {
      Serial.println(F("    answer present but not numeric -> UNKNOWN."));
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("AT+CGNSSMODE? rejected -> mode UNKNOWN (never a false PASS).");
  } else {
    Serial.print(F("    query did not complete "));
    printFailure("", at);
  }

  if (at.desynchronized()) {
    return;
  }

  // --- AT+CGNSSNMEA?: active NMEA sentences (raw) --------------------------
  Serial.println(F("  > AT+CGNSSNMEA?  (active NMEA sentences, raw)"));
  if (at.send("AT+CGNSSNMEA?", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    const parsers::UrcText t = parsers::parseUrcText(response, "+CGNSSNMEA:");
    if (t.present && !t.text.empty()) {
      report.gnss_nmea_measured = true;
      report.gnss_nmea = t.text;
      Serial.print(F("    sentences: "));
      Serial.println(redact(t.text).c_str());
    } else {
      Serial.println(F("    answer present but no sentence list -> UNKNOWN."));
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("AT+CGNSSNMEA? rejected -> NMEA list UNKNOWN.");
  } else {
    Serial.print(F("    query did not complete "));
    printFailure("", at);
  }

  if (at.desynchronized()) {
    return;
  }

  // --- AT+CGPSNMEARATE?: NMEA output rate (raw) ---------------------------
  Serial.println(F("  > AT+CGPSNMEARATE?  (NMEA output rate, raw)"));
  if (at.send("AT+CGPSNMEARATE?", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    const parsers::UrcInt r = parsers::parseUrcInt(response, "+CGPSNMEARATE:");
    if (r.parsed) {
      report.gnss_nmea_rate_measured = true;
      report.gnss_nmea_rate = r.value;
      Serial.print(F("    rate value: "));
      Serial.println(r.value);
    } else {
      Serial.println(F("    answer present but not numeric -> UNKNOWN."));
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("AT+CGPSNMEARATE? rejected -> rate UNKNOWN.");
  } else {
    Serial.print(F("    query did not complete "));
    printFailure("", at);
  }

  if (at.desynchronized()) {
    return;
  }

  // AT+CGNSSPROD is deliberately NOT queried: this A7670E firmware build did not
  // answer it and the resulting timeout desynchronised the AT channel. GNSS
  // product info is not required for this diagnosis, so it is left out entirely.
}

// Maps a probe command's result to the pure flow's probe outcome. "Answered"
// requires a terminal OK AND a well-formed payload; a terminal ERROR is
// "Rejected"; anything else (timeout/no line/not well-formed) is inconclusive.
parsers::GnssProbeOutcome probeOutcome(bool ok, at::Status status, bool wellFormed) {
  if (ok) {
    return wellFormed ? parsers::GnssProbeOutcome::Answered
                      : parsers::GnssProbeOutcome::Inconclusive;
  }
  if (status == at::Status::ModemError) {
    return parsers::GnssProbeOutcome::Rejected;
  }
  return parsers::GnssProbeOutcome::Inconclusive;
}

// Maps a terminal command result to the pure flow's command outcome.
parsers::GnssCmdOutcome commandOutcome(bool ok, at::Status status) {
  if (ok) {
    return parsers::GnssCmdOutcome::Accepted;
  }
  if (status == at::Status::ModemError) {
    return parsers::GnssCmdOutcome::Rejected;
  }
  return parsers::GnssCmdOutcome::NotAccepted;
}

// Bounded GNSS readiness sequence. Runs the pure parsers::GnssReadyFlow against
// the real AT client and records the FOUR separate facts the summary reports:
// initial power state, power command accepted, engine ready, recovery. Every
// wait is bounded by appcfg limits AND by the shared 10-minute GNSS deadline,
// so this can never block. The READY wait uses waitForLine(), which never
// latches a desync -- a missed URC is NOT a lost AT channel.
// ===========================================================================
// 6h) CGNSSINFO vs NMEA DOP -- SAME session, monotonic gap (coordinate-free).
// The AT+CGNSSINFO DOP and the NMEA GGA(HDOP)/GSA(PDOP,HDOP,VDOP) are taken in
// the same run and printed SEPARATELY (they are NEVER averaged). The single UART
// is owned by one command at a time: NMEA is STOPPED before each CGNSSINFO
// query. GSA carries no time-of-day, so NO "identical epoch" is claimed -- only
// the monotonic gap between the AT query and the NMEA window is reported.
void compareCgnssNmeaDop(AtClient& at, Report& report) {
  logger::section("6h) CGNSSINFO vs NMEA DOP (same session)");
  logger::note("Values are printed SEPARATELY and never averaged; GSA carries no");
  logger::note("time-of-day, so only the monotonic gap is reported (no epoch claim).");
  const int rounds = 3;
  for (int r = 1; r <= rounds; ++r) {
    if (at.desynchronized()) {
      logger::note("AT channel desynchronised -> DOP comparison stopped.");
      return;
    }
    // 1) AT+CGNSSINFO with NMEA OFF (single UART owner).
    std::string resp;
    parsers::CgnssInfo ci;
    if (at.send("AT+CGNSSINFO", resp, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
      ci = parsers::parseCgnssInfo(resp);
    }
    const uint32_t t0 = millis();
    if (at.desynchronized()) {
      logger::note("AT channel desynchronised -> DOP comparison stopped.");
      return;
    }
    // 2) Short bounded NMEA window, then stop again.
    if (!at.send("AT+CGNSSTST=1", resp, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
      logger::note("NMEA start failed -> DOP comparison stopped.");
      (void)stopNmeaStream(at);
      return;
    }
    NmeaContext ctx;
    (void)at.listen(appcfg::GNSS_DOP_LISTEN_MS, nmeaOnLine, &ctx);
    const bool stopped = stopNmeaStream(at);
    const uint32_t t1 = millis();
    const parsers::NmeaSummary& s = ctx.summary;

    report.dop_cmp_rounds = r;
    if (s.sawGsa) {
      report.nmea_saw_gsa = true;
    }
    if (s.ggaHdopValid) {
      report.cmp_gga_hdop = s.ggaHdop;
    }
    report.cmp_gap_ms = t1 - t0;

    Serial.print(F("  [cmp "));
    Serial.print(r);
    Serial.print(F("] cgnss: fixMode="));
    Serial.print(ci.fixMode);
    Serial.print(F(" sats="));
    Serial.print(ci.satsUsed);
    Serial.print(F(" pdop="));
    Serial.print(ci.dopParsed ? ci.pdop : -1.0, 1);
    Serial.print(F(" hdop="));
    Serial.print(ci.dopParsed ? ci.hdop : -1.0, 1);
    Serial.print(F(" | ggaHdop="));
    Serial.print(s.ggaHdopValid ? s.ggaHdop : -1.0, 1);
    Serial.print(F(" | gsaSent="));
    Serial.print(s.gsaSentenceCount);
    Serial.print(F(" badCs="));
    Serial.print(s.badChecksumCount);
    Serial.print(F(" gap="));
    Serial.print(t1 - t0);
    Serial.print(F(" ms streamOff="));
    Serial.println(stopped ? F("yes") : F("no"));

    if (s.gsaCount == 0) {
      Serial.println(F("    (no GSA entry in this window)"));
    }
    for (int i = 0; i < s.gsaCount; ++i) {
      const parsers::NmeaSummary::GsaEntry& g = s.gsa[i];
      Serial.print(F("    GSA "));
      Serial.print(g.talker);
      Serial.print(F(" systemId="));
      Serial.print(g.systemId);
      Serial.print(F(" fixType="));
      Serial.print(g.fixTypeValid ? g.fixType : -1);
      Serial.print(F(" pdop="));
      Serial.print(g.pdopValid ? g.pdop : -1.0, 1);
      Serial.print(F(" hdop="));
      Serial.print(g.hdopValid ? g.hdop : -1.0, 1);
      Serial.print(F(" vdop="));
      Serial.println(g.vdopValid ? g.vdop : -1.0, 1);
      // Agreement (report ONLY; no threshold is changed here).
      if (g.pdopValid && g.hdopValid && ci.dopParsed) {
        const double dp = ci.pdop > g.pdop ? ci.pdop - g.pdop : g.pdop - ci.pdop;
        const double dh = ci.hdop > g.hdop ? ci.hdop - g.hdop : g.hdop - ci.hdop;
        if (dp <= 0.5 * (1.0 + g.pdop) && dh <= 0.5 * (1.0 + g.hdop)) {
          ++report.dop_cmp_agree;
        }
      }
    }
    if (at.desynchronized()) {
      logger::note("AT channel desynchronised after the NMEA window -> stopping.");
      return;
    }
  }
}

void runGnssReadyFlow(AtClient& at, Report& report, uint32_t gnssStartMs) {
  parsers::GnssReadyPlan plan;
  plan.readyWaitMs = appcfg::GNSS_READY_WAIT_MS;
  plan.offConfirmWaitMs = appcfg::GNSS_POWEROFF_CONFIRM_MS;
  plan.probeTimeoutMs = appcfg::GNSS_READY_PROBE_TIMEOUT_MS;
  plan.maxProbeRounds = appcfg::GNSS_READY_MAX_PROBES;
  plan.maxOffConfirmAttempts = appcfg::GNSS_POWEROFF_MAX_TRIES;
  plan.allowRecovery = appcfg::GNSS_RECOVERY_ALLOWED;

  parsers::GnssReadyFlow flow(plan);
  const uint32_t deadlineMs = gnssStartMs + appcfg::GNSS_FIX_RETRY_BUDGET_MS;

  logger::section("6a) GNSS readiness (bounded: READY URC / probes / one recovery)");
  logger::note("The engine must be READY before NMEA routing. A terminal OK on");
  logger::note("AT+CGNSSPWR=1 only means 'accepted', NOT 'ready'.");

  std::string response;
  bool readyInAnswer = false;  // "+CGNSSPWR: READY!" already seen in a response

  while (!flow.finished()) {
    if (at.desynchronized()) {
      return;
    }
    if (static_cast<int32_t>(deadlineMs - millis()) <= 0) {
      logger::note("GNSS 10-minute budget reached during the ready flow -> stopping.");
      return;
    }

    switch (flow.action()) {
      case parsers::GnssReadyAction::QueryPowerState:
      case parsers::GnssReadyAction::ConfirmPowerOff: {
        const bool confirm =
            (flow.action() == parsers::GnssReadyAction::ConfirmPowerOff);
        Serial.println(confirm ? F("  > AT+CGNSSPWR?  (recovery: confirm OFF)")
                               : F("  > AT+CGNSSPWR?  (GNSS power state)"));
        std::string resp;
        parsers::GnssPowerState state = parsers::GnssPowerState::Unknown;
        if (at.send("AT+CGNSSPWR?", resp, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
          state = parsers::parseGnssPowerState(resp);
          if (state == parsers::GnssPowerState::On) {
            Serial.println(F("    GNSS reports: powered ON."));
          } else if (state == parsers::GnssPowerState::Off) {
            Serial.println(F("    GNSS reports: powered OFF."));
          } else {
            Serial.println(
                F("    power-state line present but not understood -> UNKNOWN."));
            printLines(resp);
          }
        } else {
          Serial.print(F("    power-state query did not return OK "));
          printFailure("", at);
          if (!resp.empty()) {
            printLines(resp);
          }
          logger::note("This is UNCERTAIN, not proof that GNSS is unsupported.");
        }
        if (!confirm) {
          report.gnss_power_state_measured = true;
          report.gnss_power_state =
              (state == parsers::GnssPowerState::On)
                  ? Tri::Yes
                  : (state == parsers::GnssPowerState::Off ? Tri::No : Tri::Unknown);
        }
        flow.feedPowerState(state);
        break;
      }

      case parsers::GnssReadyAction::SendPowerOn:
      case parsers::GnssReadyAction::SendPowerOnAgain: {
        const bool again =
            (flow.action() == parsers::GnssReadyAction::SendPowerOnAgain);
        report.gnss_power_measured = true;
        Serial.println(again ? F("  > AT+CGNSSPWR=1  (recovery: power on again)")
                             : F("  > AT+CGNSSPWR=1  (power on GNSS)"));
        const bool ok =
            at.send("AT+CGNSSPWR=1", response, appcfg::AT_TIMEOUT_POWER_MS, 1);
        if (ok) {
          report.gnss_power = Tri::Yes;
          report.gnss_power_cmd_accepted = true;  // accepted, NOT "ready"
          printLines(response);                   // typically "+CGNSSPWR: READY!"
          if (response.find("+CGNSSPWR: READY!") != std::string::npos) {
            readyInAnswer = true;
          }
        } else {
          report.gnss_power = Tri::Unknown;
          Serial.print(F("    command did not return OK "));
          printFailure("", at);
          if (!response.empty()) {
            printLines(response);
          }
          logger::note("ERROR/UNCERTAIN -- this does NOT prove GNSS is unsupported.");
        }
        flow.feedPowerOn(commandOutcome(ok, at.lastStatus()));
        break;
      }

      case parsers::GnssReadyAction::WaitReady:
      case parsers::GnssReadyAction::WaitReadyAgain: {
        bool seen = false;
        if (readyInAnswer) {
          Serial.println(
              F("  '+CGNSSPWR: READY!' was already in the power-on answer."));
          seen = true;
          readyInAnswer = false;
        } else {
          Serial.print(F("  Waiting for the '+CGNSSPWR: READY!' URC (max "));
          Serial.print(plan.readyWaitMs / 1000);
          Serial.println(F(" s)..."));
          std::string line;
          seen = at.waitForLine(plan.readyWaitMs, "+CGNSSPWR: READY!", line);
          if (seen) {
            Serial.print(F("    -> "));
            Serial.println(redact(line).c_str());
          } else {
            logger::note("No READY URC within the bound; the URC may have been missed");
            logger::note("(the engine may already be running). This wait NEVER");
            logger::note("desynchronises the channel -- a bounded probe follows.");
          }
        }
        if (seen) {
          report.gnss_ready_urc_seen = true;
        }
        flow.feedReadyWait(seen);
        break;
      }

      case parsers::GnssReadyAction::ProbeFixQueries: {
        Serial.println(F("  Readiness probe: AT+CGPSINFO + AT+CGNSSINFO"));
        bool cgpsWellFormed = false;
        (void)queryCgpsInfo(at, report, &cgpsWellFormed);
        if (at.desynchronized()) {
          return;
        }
        const at::Status cgpsStatus = at.lastStatus();
        bool cgnssWellFormed = false;
        (void)queryCgnssInfo(at, report, &cgnssWellFormed);
        if (at.desynchronized()) {
          return;
        }
        const at::Status cgnssStatus = at.lastStatus();
        flow.feedProbe(
            probeOutcome(cgpsStatus == at::Status::Ok, cgpsStatus, cgpsWellFormed),
            probeOutcome(cgnssStatus == at::Status::Ok, cgnssStatus, cgnssWellFormed));
        break;
      }

      case parsers::GnssReadyAction::SendPowerOff: {
        Serial.println(
            F("  > AT+CGNSSPWR=0  (recovery: power-cycle the GNSS engine)"));
        logger::note("Temporary engine power-cycle only; no persistent setting changes.");
        report.gnss_recovery_used = true;
        const bool ok =
            at.send("AT+CGNSSPWR=0", response, appcfg::AT_TIMEOUT_CMD_MS, 1);
        if (ok) {
          printLines(response);
        } else {
          Serial.print(F("    command did not return OK "));
          printFailure("", at);
        }
        flow.feedPowerOff(commandOutcome(ok, at.lastStatus()));
        break;
      }

      case parsers::GnssReadyAction::Done:
      case parsers::GnssReadyAction::GiveUp:
        break;
    }
  }

  report.gnss_power_cmd_accepted =
      report.gnss_power_cmd_accepted || flow.powerOnAccepted();
  report.gnss_ready_urc_seen = report.gnss_ready_urc_seen || flow.readyUrcSeen();
  report.gnss_ready_via_wellformed = flow.readyViaWellFormed();
  report.gnss_recovery_used = report.gnss_recovery_used || flow.recoveryUsed();

  if (flow.finished() && flow.result() == parsers::GnssReadyResult::Ready) {
    report.gnss_engine_ready = Tri::Yes;
    Serial.print(F("  GNSS engine READY ("));
    Serial.print(parsers::gnssReadyReasonText(flow.reason()).c_str());
    Serial.println(F(")."));
  } else {
    report.gnss_engine_ready = Tri::Unknown;
    if (at.desynchronized()) {
      logger::note("Readiness UNVERIFIED: the AT channel lost synchronisation.");
    } else {
      Serial.println(
          F("  GNSS engine readiness NOT confirmed within the bounded window."));
      logger::note("Both position queries kept failing: recording UNKNOWN. The NMEA");
      logger::note("routing and the 10-minute fix search are SKIPPED -- repeating the");
      logger::note("same ERROR commands for 10 minutes would say nothing new.");
    }
  }

  if (report.gnss_recovery_used) {
    Serial.print(F("  Recovery power-cycle used ONCE; readiness "));
    Serial.println(report.gnss_engine_ready == Tri::Yes ? F("restored.")
                                                        : F("still not confirmed."));
  }
}

void runGnss(AtClient& at, Report& report) {
  logger::section("6) GNSS (integrated in the A7670E, controlled over AT)");
  std::string response;

  // The SINGLE 10-minute GNSS budget starts NOW and covers the WHOLE section:
  // the readiness flow, the recovery power-cycle and the fix search. Every wait
  // is clipped to this one deadline (see runGnssFixRetries / config.h).
  const uint32_t gnssStartMs = millis();

  // --- 6a) Bounded readiness flow (state ON/OFF, READY URC, probes, recovery) -
  runGnssReadyFlow(at, report, gnssStartMs);

  if (at.desynchronized()) {
    return;  // caller reports the remaining checks as SKIP
  }

  // --- 6b2) Antenna & GNSS configuration (READ-ONLY) -----------------------
  // Informational read-only queries; they WRITE nothing and consume little of the
  // shared budget. Run after the ready flow so they cannot hide the READY URC.
  runGnssAntennaSignal(at, report);

  if (at.desynchronized()) {
    return;
  }

  // The GNSS section reached the NMEA / fix-search decision point.
  report.gnss_search_reached = true;

  // --- 6c/6d GATE: never route NMEA or search for a fix on an engine that was
  //             never confirmed READY. This is the fix for the real-hardware
  //             case where both position queries kept returning ERROR.
  if (report.gnss_engine_ready != Tri::Yes) {
    report.gnss_nmea_skipped = true;
    report.nmea_stream = Tri::Unknown;
    report.nmea_fix = Tri::Unknown;
    logger::note("Skipping the NMEA port routing and the 10-minute fix search: the");
    logger::note("GNSS engine was never confirmed ready. The failing ERROR queries");
    logger::note("are NOT repeated for 10 minutes.");
    return;
  }

  // When readiness was confirmed by the READY URC (so NO probe ran), take ONE
  // explicit fix measurement so the report still carries CGPSINFO/CGNSSINFO.
  if (!report.cgpsinfo_measured) {
    (void)queryCgpsInfo(at, report);
    if (at.desynchronized()) {
      return;
    }
  }
  if (!report.cgnssinfo_measured) {
    (void)queryCgnssInfo(at, report);
    if (at.desynchronized()) {
      return;
    }
  }

  // --- 6e) Route NMEA to the ESP32 UART (AT+CGNSSPORTSWITCH=0,1) -----------
  // Done BEFORE starting the stream so the sentences reach THIS UART. A
  // rejected/unsupported command is UNKNOWN (never a false PASS) and the
  // sequence continues safely.
  report.gnss_portswitch_measured = true;
  Serial.println(F("  > AT+CGNSSPORTSWITCH=0,1  (route NMEA to the ESP32 UART)"));
  if (at.send("AT+CGNSSPORTSWITCH=0,1", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    report.gnss_portswitch_supported = true;
    report.gnss_portswitch = Tri::Yes;
    printLines(response);
  } else if (at.lastStatus() == at::Status::ModemError) {
    report.gnss_portswitch = Tri::Unknown;
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("Routing errored -> UNKNOWN (NOT 'unsupported' and NOT a PASS).");
    logger::note("Continuing safely; NMEA may still reach this UART.");
  } else {
    report.gnss_portswitch = Tri::Unknown;
    Serial.print(F("    command did not complete "));
    printFailure("", at);
    logger::note("Routing state is UNCERTAIN. Continuing safely.");
  }

  if (at.desynchronized()) {
    return;
  }

  // --- 6f) NMEA listen (AT+CGNSSTST), strictly bounded ---------------------
  // The stop command is ALWAYS issued afterwards -- on every exit and error
  // path -- because the stream keeps the line busy by design and would
  // otherwise stay on, hiding the AT channel from any later command.
  bool streamStartSent = false;
  bool streamEnabled = false;

  Serial.println(F("  > AT+CGNSSTST=1  (start NMEA output)"));
  streamStartSent = true;
  if (at.send("AT+CGNSSTST=1", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    streamEnabled = true;
    printLines(response);
  } else {
    report.nmea_stream = Tri::Unknown;
    report.nmea_fix = Tri::Unknown;
    Serial.print(F("    start command did not return OK "));
    printFailure("", at);
    if (!response.empty()) {
      printLines(response);
    }
    logger::note("NMEA stream state is UNCERTAIN (it may or may not have started).");
  }

  if (streamEnabled && !at.desynchronized()) {
    report.nmea_stream_measured = true;
    Serial.print(F("  Listening for NMEA (max "));
    Serial.print(appcfg::GNSS_NMEA_LISTEN_MS / 1000);
    Serial.println(F(" s); coordinates are never printed."));

    NmeaContext ctx;
    (void)at.listen(appcfg::GNSS_NMEA_LISTEN_MS, nmeaOnLine, &ctx);
    const parsers::NmeaSummary& summary = ctx.summary;

    Serial.print(F("    sentences: GGA="));
    Serial.print(shortYesNo(summary.sawGga));
    Serial.print(F("  GSV="));
    Serial.print(shortYesNo(summary.sawGsv));
    Serial.print(F("  RMC="));
    Serial.println(shortYesNo(summary.sawRmc));

    if (summary.sentenceCount > 0) {
      report.nmea_stream = Tri::Yes;
      report.nmea_saw_gga = summary.sawGga;
      report.nmea_saw_gsv = summary.sawGsv;
      report.nmea_saw_rmc = summary.sawRmc;
      report.nmea_fix = summary.fix ? Tri::Yes : Tri::No;
      report.nmea_satellites_in_view =
          summary.satellitesInViewValid ? summary.satellitesInView : -1;
      report.nmea_satellites_used =
          summary.satellitesUsedValid ? summary.satellitesUsed : -1;

      // Signal strength (C/N0) and per-constellation counts. This is exactly what
      // separates "in view" from "usable" (for example 17 seen but 0 used).
      report.nmea_signal_data = summary.hasSignalData;
      report.nmea_sats_with_signal = summary.satellitesWithSignal;
      report.nmea_max_snr = summary.maxSnrValid ? summary.maxSnr : -1;
      report.nmea_avg_snr = summary.avgSnrValid ? summary.avgSnr : -1;
      report.nmea_gps_in_view_valid = summary.gpsInViewValid;
      report.nmea_gps_in_view = summary.gpsInViewValid ? summary.gpsInView : -1;
      report.nmea_glonass_in_view_valid = summary.glonassInViewValid;
      report.nmea_glonass_in_view =
          summary.glonassInViewValid ? summary.glonassInView : -1;
      report.nmea_beidou_in_view_valid = summary.beidouInViewValid;
      report.nmea_beidou_in_view =
          summary.beidouInViewValid ? summary.beidouInView : -1;
      report.nmea_galileo_in_view_valid = summary.galileoInViewValid;
      report.nmea_galileo_in_view =
          summary.galileoInViewValid ? summary.galileoInView : -1;

      if (summary.satellitesInViewValid) {
        Serial.print(F("    satellites in view: "));
        Serial.println(summary.satellitesInView);
      } else {
        Serial.println(F("    satellites in view: not reported"));
      }
      printConstellationCounts(summary);
      if (summary.satellitesUsedValid) {
        Serial.print(F("    satellites used for a fix: "));
        Serial.println(summary.satellitesUsed);
      }
      Serial.print(F("    satellites with a signal (GSV C/N0>0): "));
      Serial.println(summary.satellitesWithSignal);
      if (summary.maxSnrValid) {
        Serial.print(F("    C/N0  max/avg: "));
        Serial.print(summary.maxSnr);
        Serial.print(F(" / "));
        Serial.print(summary.avgSnrValid ? summary.avgSnr : -1);
        Serial.println(F(" dBHz"));
      } else {
        Serial.println(F("    C/N0: n/a -- NO satellite reported a signal level."));
      }
      Serial.print(F("    NMEA fix: "));
      Serial.println(summary.fix ? F("yes")
                                 : F("no (sentences flow, but no position fix)"));

      // GSA: fix type + PDOP/HDOP/VDOP, EACH talker/system on its own line (never
      // merged or averaged). GSA has no time-of-day, so it is never tied to an epoch.
      report.nmea_saw_gsa = summary.sawGsa;
      if (summary.sawGsa) {
        Serial.print(F("    GGA HDOP: "));
        if (summary.ggaHdopValid) {
          Serial.println(summary.ggaHdop, 1);
        } else {
          Serial.println(F("n/a"));
        }
        for (int i = 0; i < summary.gsaCount; ++i) {
          const parsers::NmeaSummary::GsaEntry& g = summary.gsa[i];
          Serial.print(F("    GSA "));
          Serial.print(g.talker);
          Serial.print(F(" systemId="));
          Serial.print(g.systemId);
          Serial.print(F(" fixType="));
          Serial.print(g.fixTypeValid ? g.fixType : -1);
          Serial.print(F(" pdop="));
          Serial.print(g.pdopValid ? g.pdop : -1.0, 1);
          Serial.print(F(" hdop="));
          Serial.print(g.hdopValid ? g.hdop : -1.0, 1);
          Serial.print(F(" vdop="));
          Serial.println(g.vdopValid ? g.vdop : -1.0, 1);
        }
      }

      if (!summary.hasSignalData) {
        if (summary.sawGsv) {
          logger::note("GSV sentences were seen but NO satellite reported a signal");
          logger::note("level (C/N0 all 0/absent): the satellites are in view but carry");
          logger::note("no usable signal -- this points to a missing/disconnected GNSS");
          logger::note("antenna or an unpowered active-antenna supply (check");
          logger::note("AT+CVAUXS?/AT+CVAUXV?), NOT to a software/query problem.");
        } else {
          logger::note("No GSV sentences were seen, so no C/N0 signal level could be");
          logger::note("measured in this window.");
        }
      }
    } else {
      report.nmea_stream = Tri::No;
      report.nmea_fix = Tri::Unknown;
      Serial.println(F("    no NMEA sentences were seen during the listen window."));
      logger::note("No NMEA output usually means the stream was not started, the");
      logger::note("sentence output is disabled, or the GNSS engine is not running.");
    }
  }

  // --- 6g) ALWAYS stop the NMEA stream (every exit/error path) -------------
  // The stop is guaranteed here and re-verified at the very end of the GNSS
  // section, so the stream is off before any retry query runs.
  bool nmeaStopConfirmed = false;
  if (streamStartSent) {
    nmeaStopConfirmed = stopNmeaStream(at);
  }

  // --- Derived explanation: query/software vs satellite-signal -------------
  report.gnss_search_reached = true;
  const bool anyFix = (report.cgpsinfo_fix == Tri::Yes) ||
                      (report.cgnssinfo_fix == Tri::Yes) ||
                      (report.nmea_fix == Tri::Yes);
  if (anyFix) {
    logger::note("A validated GNSS fix was obtained. Coordinates are intentionally");
    logger::note("masked; only fix status and satellite counts are reported here.");
  } else {
    // No fix after the bounded listen: keep GNSS ON and re-query both commands
    // in a bounded loop. The NMEA stream was stopped above, so the AT channel
    // is clean for these queries.
    logger::note("No fix after the bounded NMEA listen; GNSS is left POWERED ON.");
    if (runGnssFixRetries(at, report, nmeaStopConfirmed, gnssStartMs)) {
      logger::note("A validated GNSS fix was obtained during the search");
      logger::note("(coordinates masked; only fix status is reported).");
    }
  }

  // --- Verify the NMEA stream is OFF in EVERY case -------------------------
  if (streamStartSent) {
    if (at.desynchronized()) {
      logger::note("NMEA stream state UNVERIFIED: the AT channel lost synchronisation.");
      logger::note("Restart (power-cycle) the device to be safe.");
    } else if (!nmeaStopConfirmed) {
      nmeaStopConfirmed = stopNmeaStream(at);
    }
    if (nmeaStopConfirmed) {
      Serial.println(F("  NMEA stream verified OFF (AT+CGNSSTST=0)."));
    }
  }

  // --- 6h) CGNSSINFO vs NMEA DOP, SAME session (sync required) --------------
  if (!at.desynchronized()) {
    compareCgnssNmeaDop(at, report);
  } else {
    logger::note("AT channel desynchronised -> DOP comparison skipped.");
  }

  if (report.cgpsinfo_fix == Tri::Yes || report.cgnssinfo_fix == Tri::Yes ||
      report.nmea_fix == Tri::Yes) {
    return;
  }

  logger::note("No GNSS fix was obtained. The checks above separate a QUERY/software");
  logger::note("problem from a SATELLITE-signal problem:");
  logger::note("- an AT ERROR/UNCERTAIN on CGPSINFO/CGNSSINFO points to a query or");
  logger::note("  firmware-support problem;");
  logger::note("- a well-formed all-empty answer means 'no fix yet' (signal/antenna);");
  logger::note("- NMEA sentences flowing (GSV) with satellites but no fix means weak");
  logger::note("  or partial satellite visibility / still acquiring;");
  logger::note("- no NMEA sentences at all means the stream/engine is not running.");
  logger::note("Common causes: GNSS antenna not on the IPEX1 connector; indoors");
  logger::note("(GNSS needs open sky); the module is still cold-starting. All waits");
  logger::note("are bounded -- the firmware never blocks forever.");
}

// ===========================================================================
// 5b) Packet data / PDP context (READ-ONLY)
//
// First, READ-ONLY stage of the IoT-SIM packet-data diagnosis. It only QUERIES:
//   AT+CGATT?   -- is the modem attached to the packet data network?
//   AT+CGDCONT? -- which PDP contexts exist (id + PDP type + APN present/absent)?
//   AT+CGACT?   -- which PDP contexts are ACTIVE?
//   AT+CNACT?   -- optional data-context state (if the build supports it).
//
// It NEVER writes/changes the APN, NEVER activates/deactivates a context and
// NEVER opens a ping/DNS/HTTP/MQTT/Traccar connection. The APN VALUE and any
// assigned IP address are masked; only the context id, the PDP type, whether an
// APN is defined and the attached/active state are reported. Every wait is
// bounded (AT_TIMEOUT_CMD_MS, AT_MAX_RETRIES), so this section always terminates.
//
// A command that returns ERROR (for example an unsupported AT+CNACT?) is
// reported as UNKNOWN -- never as a false PASS.
// ===========================================================================
void runPacketData(AtClient& at, Report& report) {
  logger::section("5b) Packet data / PDP context (READ-ONLY)");
  logger::note("Read-only: no APN is written/changed and no PDP context is activated/");
  logger::note("deactivated. APN values and assigned IP addresses are masked; only the");
  logger::note("context id, PDP type, APN present/absent and the attached/active state");
  logger::note("are shown. No ping/DNS/HTTP/MQTT/Traccar connection is made.");

  std::string response;

  // --- AT+CGATT?: packet-domain attach state -------------------------------
  Serial.println(F("  > AT+CGATT?  (packet data network attach state)"));
  report.pd_attached_queried = true;
  if (at.send("AT+CGATT?", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    switch (parsers::parseCgatt(response)) {
      case parsers::AttachState::Attached:
        report.pd_attached = Tri::Yes;
        Serial.println(F("    attached to the packet data network."));
        break;
      case parsers::AttachState::Detached:
        report.pd_attached = Tri::No;
        Serial.println(F("    NOT attached to the packet data network."));
        break;
      case parsers::AttachState::Unknown:
        report.pd_attached = Tri::Unknown;
        Serial.println(F("    answer present but not understood -> UNKNOWN."));
        break;
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    report.pd_attached = Tri::Unknown;
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("Rejected -> attach state UNKNOWN (NOT 'detached', NOT a FAIL).");
  } else {
    report.pd_attached = Tri::Unknown;
    Serial.print(F("    query did not complete "));
    printFailure("", at);
  }

  if (at.desynchronized()) {
    return;  // caller reports the remaining checks as SKIP
  }

  // --- AT+CGDCONT?: defined PDP contexts -----------------------------------
  Serial.println(F("  > AT+CGDCONT?  (defined PDP contexts: id + type + APN present)"));
  report.pd_cgdcont_queried = true;
  if (at.send("AT+CGDCONT?", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    parsers::PdpContexts contexts;
    if (parsers::parseCgdcont(response, contexts) && contexts.present) {
      std::string summary;
      for (size_t i = 0; i < contexts.items.size(); ++i) {
        const parsers::PdpContext& c = contexts.items[i];
        if (!summary.empty()) {
          summary += "; ";
        }
        summary += "cid=";
        summary += (c.cid >= 0) ? std::to_string(c.cid) : std::string("?");
        summary += " pdp=";
        summary += c.pdpType.empty() ? std::string("?") : c.pdpType;
        summary += c.apnPresent ? " apn=present" : " apn=absent";
      }
      report.pd_cgdcont_contexts = static_cast<int>(contexts.items.size());
      // Stored redacted as defence-in-depth: the derived summary contains only
      // id/type/presence, but redaction guarantees no IP-like text can leak even
      // if a modem field carried one.
      report.pd_cgdcont_summary = redact(summary);
      if (report.pd_cgdcont_summary.empty()) {
        Serial.println(F("    context line(s) present but not usable -> UNKNOWN."));
      } else {
        Serial.print(F("    "));
        Serial.println(report.pd_cgdcont_summary.c_str());
        logger::note("Only the context id, PDP type and APN present/absent are shown;");
        logger::note("the APN value itself is never logged (masked by omission).");
      }
    } else {
      Serial.println(F("    query OK but no +CGDCONT context line -> UNKNOWN."));
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("CGDCONT rejected -> context list UNKNOWN (NOT an empty list).");
  } else {
    Serial.print(F("    query did not complete "));
    printFailure("", at);
  }

  if (at.desynchronized()) {
    return;
  }

  // --- AT+CGACT?: PDP context activation -----------------------------------
  Serial.println(F("  > AT+CGACT?  (PDP context activation state)"));
  report.pd_cgact_queried = true;
  if (at.send("AT+CGACT?", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    parsers::PdpActivations acts;
    if (parsers::parseCgact(response, acts) && acts.present) {
      int active = 0;
      int total = 0;
      std::string summary;
      for (size_t i = 0; i < acts.items.size(); ++i) {
        const parsers::PdpActivation& a = acts.items[i];
        ++total;
        if (a.parsed && a.state == 1) {
          ++active;
        }
        if (!summary.empty()) {
          summary += "; ";
        }
        summary += "cid=";
        summary += (a.cid >= 0) ? std::to_string(a.cid) : std::string("?");
        if (a.parsed) {
          summary += (a.state == 1) ? " active" : " inactive";
        } else {
          summary += " state=?";
        }
      }
      report.pd_cgact_active = active;
      report.pd_cgact_total = total;
      report.pd_cgact_summary = summary;
      if (summary.empty()) {
        Serial.println(F("    context line(s) present but not usable -> UNKNOWN."));
      } else {
        Serial.print(F("    "));
        Serial.println(summary.c_str());
      }
    } else {
      Serial.println(F("    query OK but no +CGACT context line -> UNKNOWN."));
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("CGACT rejected -> activation state UNKNOWN (NOT 'all inactive').");
  } else {
    Serial.print(F("    query did not complete "));
    printFailure("", at);
  }

  if (at.desynchronized()) {
    return;
  }

  // --- AT+CNACT? (optional build) ------------------------------------------
  Serial.println(F("  > AT+CNACT?  (data context state, if supported)"));
  report.pd_cnact_queried = true;
  if (at.send("AT+CNACT?", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    parsers::DataContexts dcs;
    if (parsers::parseCnact(response, dcs) && dcs.present) {
      int active = 0;
      std::string summary;
      for (size_t i = 0; i < dcs.items.size(); ++i) {
        const parsers::DataContext& d = dcs.items[i];
        if (!summary.empty()) {
          summary += "; ";
        }
        summary += "cid=";
        summary += (d.cid >= 0) ? std::to_string(d.cid) : std::string("?");
        if (d.stateParsed) {
          if (d.state == 1) {
            ++active;
            summary += " active";
          } else {
            summary += " inactive";
          }
        } else {
          summary += " state=?";
        }
      }
      if (summary.empty()) {
        report.pd_cnact_supported = false;
        report.pd_cnact_active = Tri::Unknown;
        Serial.println(F("    context line(s) present but not usable -> UNKNOWN."));
      } else {
        report.pd_cnact_supported = true;
        report.pd_cnact_active = (active > 0) ? Tri::Yes : Tri::No;
        report.pd_cnact_summary = redact(summary);
        Serial.print(F("    "));
        Serial.println(report.pd_cnact_summary.c_str());
        logger::note("Any assigned IP address is masked and is not shown.");
      }
    } else {
      report.pd_cnact_supported = false;
      report.pd_cnact_active = Tri::Unknown;
      Serial.println(F("    query OK but no +CNACT line -> support/state UNKNOWN."));
    }
  } else if (at.lastStatus() == at::Status::ModemError) {
    // Unsupported/absent command: ERROR must map to UNKNOWN, never a false PASS.
    report.pd_cnact_supported = false;
    report.pd_cnact_active = Tri::Unknown;
    Serial.print(F("    rejected "));
    printFailure("", at);
    logger::note("AT+CNACT? unsupported/absent on this build -> UNKNOWN (NOT a PASS and");
    logger::note("NOT 'context inactive').");
  } else {
    report.pd_cnact_supported = false;
    report.pd_cnact_active = Tri::Unknown;
    Serial.print(F("    query did not complete "));
    printFailure("", at);
    logger::note("Data-context state UNKNOWN (this is not a FAIL).");
  }
}

// ===========================================================================
// 5c) Internet transport check (READ-ONLY HTTP status)
//
// Small, BOUNDED verification of REAL packet-data internet access. It runs ONLY
// when the modem is attached (AT+CGATT? = 1) AND at least one PDP context is
// active (AT+CGACT?). It NEVER writes/changes the APN and NEVER activates or
// deactivates a context.
//
// A single GET is issued to a fixed public URL (appcfg::HTTP_TEST_URL). No IMEI,
// coordinate, APN or other user data is sent. The HTTP response body is not read
// from the modem or printed by the ESP32: only the HTTP status code and the
// response LENGTH are reported.
//
// Flow (every step bounded): AT+HTTPINIT -> AT+HTTPPARA="URL",<url> ->
// AT+HTTPACTION=0 -> wait for the +HTTPACTION URC (<= HTTP_URC_TIMEOUT_MS) ->
// AT+HTTPTERM on EVERY success/error path. A valid HTTP status (100..599) is a
// transport PASS; status 0 or a timeout is reported honestly (DNS/connection vs
// timeout as far as the modem allows); a rejected AT+HTTPINIT is UNKNOWN -- never
// a false PASS.
// ===========================================================================
bool stopHttp(AtClient& at) {
  if (at.desynchronized()) {
    logger::note("Could not send AT+HTTPTERM: the AT channel lost synchronisation.");
    logger::note("Restart (power-cycle) the device to release the HTTP service.");
    return false;
  }
  Serial.println(F("  > AT+HTTPTERM  (release the HTTP service)"));
  std::string response;
  if (at.send("AT+HTTPTERM", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    Serial.println(F("    HTTP service released."));
    return true;
  }
  Serial.print(F("    AT+HTTPTERM not confirmed "));
  printFailure("", at);
  logger::note("If the HTTP service stays open, a later run may fail until the device");
  logger::note("is restarted. This does not change the status already measured.");
  return false;
}

void runHttpCheck(AtClient& at, Report& report) {
  logger::section("5c) Internet transport check (READ-ONLY HTTP status)");

  // --- Preconditions: attached AND at least one active PDP context ----------
  if (report.pd_attached != Tri::Yes) {
    report.http_skipped = true;
    Serial.println(F("  [SKIP] AT+CGATT? is not 'attached' -> the HTTP test was not run."));
    logger::note("The internet transport test runs only when the modem is attached.");
    return;
  }
  if (report.pd_cgact_active < 1) {
    report.http_skipped = true;
    Serial.println(F("  [SKIP] no AT+CGACT context is active -> the HTTP test was not run."));
    logger::note("The internet transport test runs only when at least one PDP context is");
    logger::note("active. No command was sent (this stage never activates a context).");
    return;
  }

  report.http_ran = true;
  Serial.print(F("  URL: "));
  Serial.println(appcfg::HTTP_TEST_URL);
  logger::note("Read-only: no APN change and no context activation. Only the HTTP status");
  logger::note("code and the response LENGTH are measured; the HTTP response body is not");
  logger::note("read from the modem or printed by the ESP32, and no IMEI/coordinate/APN/");
  logger::note("device data is sent.");

  std::string response;

  // --- 1) AT+HTTPINIT ------------------------------------------------------
  Serial.println(F("  > AT+HTTPINIT  (initialise the HTTP service)"));
  if (!at.send("AT+HTTPINIT", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    report.http_supported = false;
    report.http_transport = Tri::Unknown;
    if (at.lastStatus() == at::Status::ModemError) {
      report.http_reason = "AT+HTTPINIT rejected (HTTP support UNKNOWN, not 'unsupported')";
      Serial.print(F("    rejected "));
      printFailure("", at);
      logger::note("AT+HTTPINIT returned ERROR -> HTTP transport UNKNOWN; a rejected command");
      logger::note("is never reported as a PASS.");
    } else {
      report.http_reason = "AT+HTTPINIT did not complete";
      Serial.print(F("    failed "));
      printFailure("", at);
    }
    (void)stopHttp(at);
    return;
  }

  if (at.desynchronized()) {
    return;  // channel lost: nothing else may be sent safely
  }

  // --- 2) AT+HTTPPARA="URL","http://example.com/" --------------------------
  const std::string paraCmd =
      std::string("AT+HTTPPARA=\"URL\",\"") + appcfg::HTTP_TEST_URL + "\"";
  Serial.print(F("  > "));
  Serial.println(paraCmd.c_str());
  if (!at.send(paraCmd.c_str(), response, appcfg::AT_TIMEOUT_CMD_MS,
               appcfg::AT_MAX_RETRIES)) {
    report.http_supported = false;
    report.http_transport = Tri::Unknown;
    if (at.lastStatus() == at::Status::ModemError) {
      report.http_reason = "AT+HTTPPARA rejected";
      Serial.print(F("    rejected "));
      printFailure("", at);
    } else {
      report.http_reason = "AT+HTTPPARA did not complete";
      Serial.print(F("    failed "));
      printFailure("", at);
    }
    (void)stopHttp(at);
    return;
  }

  if (at.desynchronized()) {
    return;
  }

  // --- 3) AT+HTTPACTION=0 (GET) -------------------------------------------
  Serial.println(F("  > AT+HTTPACTION=0  (GET request, status only)"));
  parsers::HttpAction action;
  bool haveAction = false;
  if (!at.send("AT+HTTPACTION=0", response, appcfg::AT_TIMEOUT_CMD_MS,
               appcfg::AT_MAX_RETRIES)) {
    report.http_transport = Tri::Unknown;
    if (at.lastStatus() == at::Status::ModemError) {
      report.http_reason = "AT+HTTPACTION rejected";
      Serial.print(F("    rejected "));
      printFailure("", at);
    } else {
      report.http_reason = "AT+HTTPACTION did not complete";
      Serial.print(F("    failed "));
      printFailure("", at);
    }
    (void)stopHttp(at);
    return;
  }

  // The URC may already have arrived together with the terminal OK.
  if (parsers::parseHttpAction(response, action) && action.present) {
    haveAction = true;
  } else if (!at.desynchronized()) {
    Serial.print(F("  Waiting up to "));
    Serial.print(appcfg::HTTP_URC_TIMEOUT_MS / 1000);
    Serial.println(F(" s for the +HTTPACTION result..."));
    std::string urc;
    if (at.waitForLine(appcfg::HTTP_URC_TIMEOUT_MS, "+HTTPACTION:", urc)) {
      haveAction = parsers::parseHttpAction(urc, action) && action.present;
    }
  }

  // --- 5) Interpret the result --------------------------------------------
  if (!haveAction || !action.parsed) {
    report.http_transport = Tri::Unknown;
    report.http_reason = "timeout: no usable +HTTPACTION within " +
                         std::to_string(appcfg::HTTP_URC_TIMEOUT_MS / 1000) + " s";
    Serial.println(F("    no usable +HTTPACTION within the bounded window -> TIMEOUT."));
    logger::note("Likely a network timeout or a stalled connection; the transport could");
    logger::note("not be confirmed. This is NOT a PASS. (No infinite wait: the check is");
    logger::note("bounded by HTTP_URC_TIMEOUT_MS.)");
  } else if (action.status >= 100 && action.status <= 599) {
    report.http_transport = Tri::Yes;
    report.http_status = action.status;
    report.http_datalen = action.datalen;
    Serial.print(F("    HTTP status "));
    Serial.print(action.status);
    Serial.print(F(", response length "));
    Serial.print(action.datalen);
    Serial.println(F(" bytes (response body not read)."));
    logger::note("A valid HTTP status was received -> internet transport PASS.");
  } else if (action.status == 0) {
    report.http_transport = Tri::No;
    report.http_datalen = action.datalen;
    report.http_reason =
        "no HTTP status (0): the request failed before any HTTP response "
        "(likely DNS or connection failure; the modem does not separate them)";
    Serial.println(F("    status 0 -> the request failed before any HTTP response."));
    logger::note("Likely DNS resolution or TCP-connection failure; AT+HTTPACTION does not");
    logger::note("distinguish them. This is a transport failure, not a PASS.");
  } else {
    report.http_transport = Tri::Unknown;
    report.http_status = action.status;
    report.http_datalen = action.datalen;
    report.http_reason =
        "unexpected HTTP status value " + std::to_string(action.status);
    Serial.print(F("    unexpected status value "));
    Serial.println(action.status);
  }

  // --- 6) AT+HTTPTERM (always, success or error) ---------------------------
  (void)stopHttp(at);
}

// ===========================================================================
// Summary
// ===========================================================================
void summaryLine(const char* name, Outcome outcome, const std::string& reason) {
  switch (outcome) {
    case Outcome::Pass:
      Serial.print(F("  [PASS]    "));
      break;
    case Outcome::Fail:
      Serial.print(F("  [FAIL]    "));
      break;
    case Outcome::Skip:
      Serial.print(F("  [SKIP]    "));
      break;
    case Outcome::Unknown:
      Serial.print(F("  [UNKNOWN] "));
      break;
  }
  Serial.print(name);
  if (outcome != Outcome::Pass && !reason.empty()) {
    Serial.print(F(" -- "));
    Serial.print(reason.c_str());
  }
  Serial.println();
}

Outcome outcomeFromTri(Tri value) {
  switch (value) {
    case Tri::Yes:
      return Outcome::Pass;
    case Tri::No:
      return Outcome::Fail;
    case Tri::Unknown:
      return Outcome::Unknown;
  }
  return Outcome::Unknown;
}

std::string registrationSummary(const Report& report) {
  std::string out;
  const Registration* items[] = {&report.creg, &report.cgreg, &report.cereg};
  const char* names[] = {"CS", "PS", "EPS"};
  for (int i = 0; i < 3; ++i) {
    const Registration& reg = *items[i];
    if (!reg.present) {
      continue;
    }
    if (!out.empty()) {
      out += "; ";
    }
    out += names[i];
    out += "=";
    out += reg.parsed ? parsers::regStateText(reg.state) : "status not parsed";
  }
  if (out.empty()) {
    out = "no registration status reported";
  }
  return out;
}

// Shared legend/tail so the desynchronised path prints the same explanation.
void printSummaryLegend() {
  logger::note("Legend: [PASS] verified, [FAIL] verified failure, [SKIP] not measured,");
  logger::note("        [UNKNOWN] measured but inconclusive.");
  logger::note("Reminder: this firmware is diagnostics only.");
  logger::note("Not implemented on purpose: IMEI writing, HTTP/Traccar upload,");
  logger::note("relay control, engine cut-off and any free-form AT console.");
  logger::note("See docs/device-test-checklist.md to record the results on real hardware.");
}

// Map between the diag and parsers outcome enums so the (host-tested) rule in
// parsers::resolveCheckOutcome() drives the summary.
parsers::CheckOutcome toCheckOutcome(Outcome o) {
  switch (o) {
    case Outcome::Pass:
      return parsers::CheckOutcome::Pass;
    case Outcome::Fail:
      return parsers::CheckOutcome::Fail;
    case Outcome::Skip:
      return parsers::CheckOutcome::Skip;
    case Outcome::Unknown:
      return parsers::CheckOutcome::Unknown;
  }
  return parsers::CheckOutcome::Unknown;
}

Outcome fromCheckOutcome(parsers::CheckOutcome c) {
  switch (c) {
    case parsers::CheckOutcome::Pass:
      return Outcome::Pass;
    case parsers::CheckOutcome::Fail:
      return Outcome::Fail;
    case parsers::CheckOutcome::Skip:
      return Outcome::Skip;
    case parsers::CheckOutcome::Unknown:
      return Outcome::Unknown;
  }
  return Outcome::Unknown;
}

// Resolve a check's summary outcome without ever downgrading an already-measured
// result to SKIP just because a LATER command desynchronised the channel.
Outcome settleOutcome(const Report& report, bool measured, bool completed,
                      Outcome measuredOutcome) {
  return fromCheckOutcome(parsers::resolveCheckOutcome(
      measured, completed, report.at_desynced, toCheckOutcome(measuredOutcome)));
}

std::string settleReason(const Report& report, bool measured, bool completed,
                         const std::string& normalReason) {
  if (!measured) {
    return report.at_desynced
               ? std::string("not measured: AT channel desynchronised (restart the device)")
               : std::string("not measured");
  }
  if (!completed && report.at_desynced) {
    return "cut short by a channel desynchronisation";
  }
  return normalReason;
}

// Explicit result of the long, bounded GNSS fix search (<= 10 min from GNSS
// power-on). A search that never ran because a fix already existed is SKIP; a
// search that ran is PASS only on a validated fix, otherwise UNKNOWN -- never a
// false FAIL, because the satellite simply did not deliver a fix in the window.
void summaryGnssSearch(const Report& report) {
  if (!report.gnss_search_reached) {
    summaryLine("GNSS 10-min fix search", Outcome::Skip,
                report.at_desynced
                    ? "not measured: AT channel desynchronised (restart the device)"
                    : "not measured");
    return;
  }
  if (report.gnss_nmea_skipped) {
    summaryLine("GNSS 10-min fix search", Outcome::Skip,
                "engine not ready -> NMEA + fix search skipped");
    return;
  }
  if (!report.gnss_search_ran) {
    summaryLine("GNSS 10-min fix search", Outcome::Skip,
                "not needed: a validated fix was already obtained");
    return;
  }
  const std::string rounds = std::to_string(report.gnss_retry_rounds);
  const std::string secs = std::to_string(report.gnss_search_elapsed_ms / 1000);
  if (report.gnss_search_fix == Tri::Yes) {
    summaryLine("GNSS 10-min fix search", Outcome::Pass,
                "validated fix after " + rounds + " round(s), " + secs +
                    " s from GNSS power-on");
    return;
  }
  summaryLine("GNSS 10-min fix search", Outcome::Unknown,
              "no fix in " + rounds + " round(s) / " + secs +
                  " s from GNSS power-on; GNSS left powered on");
}

}  // namespace

void printSummary(const Report& report) {
  logger::section("Summary");
  summaryLine("Modem AT communication", report.at_ok ? Outcome::Pass : Outcome::Fail,
              (report.at_desynced && !report.at_ok)
                  ? "AT channel desynchronised (timeout/oversized response); restart the device"
                  : "no reply to AT; check the 4G DIP switch / power / wiring");

  // From here on EVERY check is reported from its own measured/valid state. A
  // LATER desynchronisation must NOT turn an already-measured result into SKIP;
  // only checks that were never reached become SKIP.
  {
    const Outcome o = settleOutcome(report, report.modem_info_measured,
                                    report.modem_info_completed,
                                    report.modem_info_ok ? Outcome::Pass : Outcome::Fail);
    summaryLine("Modem & firmware info", o,
                settleReason(report, report.modem_info_measured,
                             report.modem_info_completed,
                             "ATI / CGMI / CGMM / CGMR not answered"));
  }
  {
    const Outcome o = settleOutcome(report, report.imei_measured, report.imei_completed,
                                    report.imei_ok ? Outcome::Pass : Outcome::Fail);
    summaryLine("IMEI read (AT+CGSN)", o,
                settleReason(report, report.imei_measured, report.imei_completed,
                             "no valid 15-digit IMEI returned"));
  }
  {
    const Outcome o = settleOutcome(report, report.sim_measured, report.sim_completed,
                                    report.sim_ok ? Outcome::Pass : Outcome::Fail);
    summaryLine("SIM ready", o,
                settleReason(report, report.sim_measured, report.sim_completed,
                             report.sim_pin_required
                                 ? "SIM PIN required (not attempted on purpose)"
                                 : "SIM not ready"));
  }

  // Registration: the real status, kept apart from "the query worked". A result
  // already parsed keeps its PASS/FAIL even if a later command desynchronises.
  {
    Outcome measured;
    if (report.any_registered()) {
      measured = Outcome::Pass;
    } else if (report.any_registration_parsed()) {
      measured = Outcome::Fail;
    } else {
      measured = Outcome::Skip;
    }
    const Outcome o = settleOutcome(report, report.network_measured,
                                    report.network_completed, measured);
    if (o == Outcome::Pass || o == Outcome::Fail) {
      summaryLine("Network registration", o, registrationSummary(report));
    } else {
      summaryLine("Network registration", o,
                  settleReason(report, report.network_measured,
                               report.network_completed,
                               "not queried / no numeric status reported"));
    }
  }

  if (!report.cops_queried || report.cops.empty()) {
    summaryLine("Operator (AT+COPS?)", Outcome::Skip, "not queried / not reported");
  } else {
    summaryLine("Operator (AT+COPS?)", Outcome::Pass, "operator: " + redact(report.cops));
  }

  if (!report.signal_queried) {
    summaryLine("Signal (AT+CSQ)", Outcome::Skip, "not queried / no +CSQ answer");
  } else if (report.signal.known()) {
    summaryLine("Signal (AT+CSQ)", Outcome::Pass,
                "RSSI " + std::to_string(report.signal.rssi) + "/31  (~" +
                    std::to_string(report.signal.dbm) + " dBm)");
  } else if (report.signal.unknown) {
    summaryLine("Signal (AT+CSQ)", Outcome::Unknown,
                "RSSI 99: signal unknown (this is not a registration statement)");
  } else {
    summaryLine("Signal (AT+CSQ)", Outcome::Unknown,
                "CSQ answered but the RSSI field was not numeric");
  }

  // Packet data / PDP context (READ-ONLY). A query that produced a usable answer
  // is a PASS with the detail explaining the state; a rejected/absent command is
  // UNKNOWN -- never a false PASS. "Detached" is a definite negative (FAIL).
  if (!report.pd_attached_queried) {
    summaryLine("Packet attach (AT+CGATT?)", Outcome::Skip,
                "not queried / AT channel desynchronised");
  } else {
    summaryLine("Packet attach (AT+CGATT?)", outcomeFromTri(report.pd_attached),
                "rejected / not understood -> UNKNOWN (not 'detached')");
  }

  if (!report.pd_cgdcont_queried || report.pd_cgdcont_summary.empty()) {
    summaryLine("PDP contexts (AT+CGDCONT?)", Outcome::Unknown,
                "no usable context list (rejected/unsupported or not parsed)");
  } else {
    summaryLine("PDP contexts (AT+CGDCONT?)", Outcome::Pass,
                report.pd_cgdcont_summary);
  }

  if (!report.pd_cgact_queried || report.pd_cgact_summary.empty()) {
    summaryLine("PDP active (AT+CGACT?)", Outcome::Unknown,
                "no usable activation list (rejected or not parsed)");
  } else {
    summaryLine("PDP active (AT+CGACT?)", Outcome::Pass,
                std::to_string(report.pd_cgact_active) + " of " +
                    std::to_string(report.pd_cgact_total) + " active: " +
                    report.pd_cgact_summary);
  }

  if (!report.pd_cnact_queried) {
    summaryLine("Data context (AT+CNACT?)", Outcome::Skip,
                "not queried / AT channel desynchronised");
  } else if (!report.pd_cnact_supported || report.pd_cnact_active == Tri::Unknown) {
    summaryLine("Data context (AT+CNACT?)", Outcome::Unknown,
                "unsupported/absent or state not parsed (not a FAIL)");
  } else if (report.pd_cnact_active == Tri::Yes) {
    summaryLine("Data context (AT+CNACT?)", Outcome::Pass,
                "an active context: " + report.pd_cnact_summary);
  } else {
    summaryLine("Data context (AT+CNACT?)", Outcome::Pass,
                "no active context: " + report.pd_cnact_summary);
  }

  // Internet transport (read-only HTTP status). PASS only for a valid HTTP status
  // (100..599); a rejected AT+HTTPINIT is UNKNOWN and a timeout/failed request is
  // reported honestly -- never a false PASS.
  if (report.http_skipped) {
    summaryLine("Internet transport (HTTP)", Outcome::Skip,
                "not run: needs AT+CGATT? attached and an active AT+CGACT context");
  } else if (!report.http_ran) {
    summaryLine("Internet transport (HTTP)", Outcome::Skip, "not run");
  } else if (!report.http_supported) {
    summaryLine("Internet transport (HTTP)", Outcome::Unknown,
                report.http_reason.empty() ? "AT+HTTPINIT rejected (support uncertain)"
                                           : report.http_reason);
  } else if (report.http_transport == Tri::Yes) {
    summaryLine("Internet transport (HTTP)", Outcome::Pass,
                "HTTP " + std::to_string(report.http_status) + ", " +
                    std::to_string(report.http_datalen) + " bytes");
  } else if (report.http_transport == Tri::No) {
    summaryLine("Internet transport (HTTP)", Outcome::Fail,
                report.http_reason.empty() ? "request failed" : report.http_reason);
  } else {
    summaryLine("Internet transport (HTTP)", Outcome::Unknown,
                report.http_reason.empty() ? "transport not confirmed"
                                           : report.http_reason);
  }

  // --- GNSS readiness: FOUR separate, accurate facts ------------------------
  // (1) Initial power state. A normal OFF start is stated plainly ("initially
  //     OFF"), never mislabelled as "not understood".
  if (!report.gnss_power_state_measured) {
    summaryLine("GNSS initial power state (AT+CGNSSPWR?)", Outcome::Skip,
                settleReason(report, false, false, "not reported"));
  } else if (report.gnss_power_state == Tri::Unknown) {
    summaryLine("GNSS initial power state (AT+CGNSSPWR?)", Outcome::Unknown,
                parsers::gnssInitialPowerStateText(parsers::GnssPowerState::Unknown));
  } else {
    const parsers::GnssPowerState s =
        (report.gnss_power_state == Tri::Yes) ? parsers::GnssPowerState::On
                                              : parsers::GnssPowerState::Off;
    summaryLine("GNSS initial power state (AT+CGNSSPWR?)", Outcome::Pass,
                parsers::gnssInitialPowerStateText(s));
  }
  // (2) Power command accepted -- explicitly NOT the same as "engine ready".
  if (!report.gnss_power_measured) {
    summaryLine("GNSS power command accepted (AT+CGNSSPWR=1)", Outcome::Skip,
                settleReason(report, false, false,
                             "not needed: the engine was already ON"));
  } else if (report.gnss_power_cmd_accepted) {
    summaryLine("GNSS power command accepted (AT+CGNSSPWR=1)", Outcome::Pass,
                "accepted (terminal OK) -- NOT proof that the engine is ready");
  } else {
    summaryLine("GNSS power command accepted (AT+CGNSSPWR=1)", Outcome::Unknown,
                "command errored -> acceptance UNKNOWN (not 'unsupported')");
  }
  // (3) Engine ready -- the ONLY fact that gates NMEA routing / fix search.
  if (report.gnss_engine_ready == Tri::Yes) {
    const parsers::GnssReadyReason why =
        report.gnss_ready_urc_seen ? parsers::GnssReadyReason::ReadyUrc
                                   : parsers::GnssReadyReason::WellFormedFix;
    summaryLine("GNSS engine ready", Outcome::Pass, parsers::gnssReadyReasonText(why));
  } else if (report.gnss_nmea_skipped || report.gnss_engine_ready == Tri::Unknown) {
    summaryLine("GNSS engine ready", Outcome::Unknown,
                "not confirmed within the bounded window; NMEA + fix search skipped");
  } else {
    summaryLine("GNSS engine ready", outcomeFromTri(report.gnss_engine_ready),
                "not confirmed");
  }
  // (4) Recovery power-cycle -- at most ONE, reported separately.
  if (!report.gnss_recovery_used) {
    summaryLine("GNSS recovery power-cycle", Outcome::Skip, "not needed");
  } else if (report.gnss_engine_ready == Tri::Yes) {
    summaryLine("GNSS recovery power-cycle", Outcome::Pass,
                "the single controlled power-cycle restored readiness");
  } else {
    summaryLine("GNSS recovery power-cycle", Outcome::Unknown,
                "ran ONCE but readiness was still not confirmed");
  }
  // AT+CGNSSPORTSWITCH=0,1 routes NMEA BEFORE AT+CGNSSTST=1. A rejected command
  // is reported as UNKNOWN, never as a false PASS.
  if (!report.gnss_portswitch_measured) {
    summaryLine("GNSS NMEA port routing (AT+CGNSSPORTSWITCH=0,1)", Outcome::Skip,
                settleReason(report, false, false, "not reported"));
  } else {
    summaryLine("GNSS NMEA port routing (AT+CGNSSPORTSWITCH=0,1)",
                outcomeFromTri(report.gnss_portswitch),
                "command errored -> routing UNKNOWN (not a false PASS)");
  }
  if (!report.cgpsinfo_measured) {
    summaryLine("GNSS fix (AT+CGPSINFO)", Outcome::Skip,
                settleReason(report, false, false, "not reported"));
  } else {
    summaryLine("GNSS fix (AT+CGPSINFO)", outcomeFromTri(report.cgpsinfo_fix),
                report.cgpsinfo_reason.empty() ? "no validated fix"
                                               : report.cgpsinfo_reason);
  }
  if (!report.cgnssinfo_measured) {
    summaryLine("GNSS fix (AT+CGNSSINFO)", Outcome::Skip,
                settleReason(report, false, false, "not reported"));
  } else {
    summaryLine("GNSS fix (AT+CGNSSINFO)", outcomeFromTri(report.cgnssinfo_fix),
                report.cgnssinfo_reason.empty() ? "no validated fix"
                                                : report.cgnssinfo_reason);
  }
  if (!report.nmea_stream_measured) {
    summaryLine("GNSS NMEA stream (AT+CGNSSTST)", Outcome::Skip,
                settleReason(report, false, false, "not reported"));
    summaryLine("GNSS NMEA fix", Outcome::Skip,
                settleReason(report, false, false, "not reported"));
    summaryLine("GNSS signal strength (GSV C/N0)", Outcome::Skip,
                settleReason(report, false, false, "not reported"));
  } else {
    summaryLine("GNSS NMEA stream (AT+CGNSSTST)", outcomeFromTri(report.nmea_stream),
                "no recognised NMEA sentence within the bounded window");
    // Never claim "sentences seen" when NO sentence was seen at all: the exact
    // wording is chosen by the host-tested helper.
    const bool anySentence = (report.nmea_stream == Tri::Yes);
    summaryLine("GNSS NMEA fix", outcomeFromTri(report.nmea_fix),
                parsers::gnssNmeaFixReason(anySentence,
                                           report.nmea_fix == Tri::Yes));
    // Signal strength: PASS only when a real C/N0 was measured; otherwise
    // UNKNOWN, explicitly reporting that no signal level was available.
    if (report.nmea_max_snr >= 0) {
      summaryLine("GNSS signal strength (GSV C/N0)", Outcome::Pass,
                  "max " + std::to_string(report.nmea_max_snr) + " / avg " +
                      std::to_string(report.nmea_avg_snr) + " dBHz, " +
                      std::to_string(report.nmea_sats_with_signal) +
                      " satellite(s) with a signal");
    } else {
      summaryLine("GNSS signal strength (GSV C/N0)", Outcome::Unknown,
                  "no signal level (C/N0) reported for any satellite");
    }
  }

  // Antenna / configuration (READ-ONLY). Informational: PASS when a value was
  // read; UNKNOWN when the command was rejected/unsupported -- never a false PASS.
  if (!report.ant_supply_measured) {
    summaryLine("GNSS antenna supply (AT+CVAUXS?/AT+CVAUXV?)", Outcome::Skip,
                settleReason(report, false, false,
                             "rejected/unsupported or not reported"));
  } else {
    std::string ant;
    if (report.ant_supply == Tri::Yes) {
      ant = "aux supply ON";
    } else if (report.ant_supply == Tri::No) {
      ant = "aux supply OFF";
    }
    if (report.ant_voltage_mv >= 0) {
      if (!ant.empty()) {
        ant += ", ";
      }
      ant += std::to_string(report.ant_voltage_mv) + " mV";
    }
    if (ant.empty()) {
      summaryLine("GNSS antenna supply (AT+CVAUXS?/AT+CVAUXV?)", Outcome::Unknown,
                  "state not understood / voltage not reported");
    } else {
      summaryLine("GNSS antenna supply (AT+CVAUXS?/AT+CVAUXV?)", Outcome::Pass, ant);
    }
  }

  // GNSS config from MODE / NMEA / RATE only (AT+CGNSSPROD is not queried).
  const bool gnss_cfg_measured = report.gnss_mode_measured ||
                                 report.gnss_nmea_measured ||
                                 report.gnss_nmea_rate_measured;
  if (!gnss_cfg_measured) {
    summaryLine("GNSS config (MODE/NMEA/RATE)", Outcome::Skip,
                settleReason(report, false, false,
                             "rejected/unsupported or not reported"));
  } else {
    std::string cfg;
    if (report.gnss_mode_measured) {
      cfg += "mode=" + std::to_string(report.gnss_mode);
    }
    if (report.gnss_nmea_rate_measured) {
      if (!cfg.empty()) {
        cfg += " ";
      }
      cfg += "rate=" + std::to_string(report.gnss_nmea_rate);
    }
    if (report.gnss_nmea_measured && !report.gnss_nmea.empty()) {
      if (!cfg.empty()) {
        cfg += " ";
      }
      cfg += "nmea=" + redact(report.gnss_nmea);
    }
    summaryLine("GNSS config (MODE/NMEA/RATE)", Outcome::Pass, cfg);
  }

  summaryGnssSearch(report);

  // Raw NMEA evidence is printed even on a PASS, so the satellite picture is
  // visible exactly when it matters most (no fix).
  std::string nmeaEvidence("GGA=");
  nmeaEvidence += shortYesNo(report.nmea_saw_gga);
  nmeaEvidence += " GSV=";
  nmeaEvidence += shortYesNo(report.nmea_saw_gsv);
  nmeaEvidence += " RMC=";
  nmeaEvidence += shortYesNo(report.nmea_saw_rmc);
  nmeaEvidence += " GSA=";
  nmeaEvidence += shortYesNo(report.nmea_saw_gsa);
  if (report.nmea_satellites_in_view >= 0) {
    nmeaEvidence += "  in-view=" + std::to_string(report.nmea_satellites_in_view);
  }
  if (report.nmea_satellites_used >= 0) {
    nmeaEvidence += "  used=" + std::to_string(report.nmea_satellites_used);
  }
  if (report.nmea_satellites_in_view >= 0) {
    nmeaEvidence += "  with-signal=" + std::to_string(report.nmea_sats_with_signal);
  }
  if (report.nmea_max_snr >= 0) {
    nmeaEvidence += "  C/N0 max=" + std::to_string(report.nmea_max_snr) +
                    " avg=" + std::to_string(report.nmea_avg_snr);
  }
  if (report.dop_cmp_rounds > 0) {
    nmeaEvidence += "  dopCmp=" + std::to_string(report.dop_cmp_agree) + "/" +
                    std::to_string(report.dop_cmp_rounds) + " gap=" +
                    std::to_string(report.cmp_gap_ms) + "ms";
  }
  if (report.nmea_gps_in_view_valid) {
    nmeaEvidence += "  GPS=" + std::to_string(report.nmea_gps_in_view);
  }
  if (report.nmea_glonass_in_view_valid) {
    nmeaEvidence += "  GLONASS=" + std::to_string(report.nmea_glonass_in_view);
  }
  if (report.nmea_beidou_in_view_valid) {
    nmeaEvidence += "  BeiDou=" + std::to_string(report.nmea_beidou_in_view);
  }
  if (report.nmea_galileo_in_view_valid) {
    nmeaEvidence += "  Galileo=" + std::to_string(report.nmea_galileo_in_view);
  }
  if (report.nmea_stream_measured) {
    Serial.print(F("  [evidence] NMEA: "));
    Serial.println(nmeaEvidence.c_str());
  }

  if (report.at_desynced) {
    Serial.println();
    logger::note("AT channel lost synchronisation: no further command was sent, because a");
    logger::note("late answer from a previous command could be mistaken for the new result.");
    logger::note("Waiting for silence is NOT a guarantee of synchronisation.");
    logger::note("Checks measured BEFORE the desynchronisation keep their real");
    logger::note("PASS/FAIL/UNKNOWN values; only checks that were never reached are SKIP.");
    logger::note("ACTION REQUIRED: restart (power-cycle) the board, then run the diagnostics again.");
  }

  Serial.println();
  printSummaryLegend();
}

// ===========================================================================
// Orchestration
// ===========================================================================
void runAll(AtClient& at, Report& report) {
  at.begin();
  delay(200);

  report.at_ok = runAtHandshake(at);
  if (channelLostSync(at, report)) {
    return;  // channel out of sync: no further command may be sent
  }
  if (!report.at_ok) {
    logger::note("Stopping early: without an AT link the remaining checks would be noise.");
    return;
  }

  report.modem_info_measured = true;
  report.modem_info_ok = runModemInfo(at);
  if (channelLostSync(at, report)) {
    return;
  }
  report.modem_info_completed = true;

  report.imei_measured = true;
  report.imei_ok = runImei(at);
  if (channelLostSync(at, report)) {
    return;
  }
  report.imei_completed = true;

  report.sim_measured = true;
  runSim(at, report);
  if (channelLostSync(at, report)) {
    return;
  }
  report.sim_completed = true;

  report.network_measured = true;
  runNetwork(at, report);
  if (channelLostSync(at, report)) {
    return;
  }
  report.network_completed = true;

  runPacketData(at, report);
  if (channelLostSync(at, report)) {
    return;
  }

  runHttpCheck(at, report);
  if (channelLostSync(at, report)) {
    return;
  }

  runGnss(at, report);
  (void)channelLostSync(at, report);
}

}  // namespace diag
