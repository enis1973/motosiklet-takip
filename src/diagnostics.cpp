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
  return parsers::redactLongDigitRuns(text);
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

// "+CGNSSPWR: <pwr>,<...>" where the FIRST field is the power state
// (0 = off, 1 = on); the later fields are other sub-statuses and are ignored.
// The actual field rules (single-field and 2..4-field forms, numeric checks)
// live in parsers::parseGnssPowerState() so they are exercised by the host
// tests. A missing/invalid answer is UNKNOWN -- never a guessed power state.
Tri parsePowerState(const std::string& response) {
  switch (parsers::parseGnssPowerState(response)) {
    case parsers::GnssPowerState::On:
      return Tri::Yes;
    case parsers::GnssPowerState::Off:
      return Tri::No;
    case parsers::GnssPowerState::Unknown:
      return Tri::Unknown;
  }
  return Tri::Unknown;
}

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
Tri queryCgpsInfo(AtClient& at, Report& report) {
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
        Serial.println(F("    -> FIX (validated; coordinates masked)"));
        break;
      case GnssResult::NoFix:
        report.cgpsinfo_fix = Tri::No;
        report.cgpsinfo_reason = "no fix yet (well-formed, empty fields)";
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
Tri queryCgnssInfo(AtClient& at, Report& report) {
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
      Serial.println(F("    -> FIX (validated; coordinates masked)"));
    } else if (info.allEmpty) {
      report.cgnssinfo_fix = Tri::No;
      report.cgnssinfo_reason = "no fix yet (well-formed, empty fields)";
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

void runGnss(AtClient& at, Report& report) {
  logger::section("6) GNSS (integrated in the A7670E, controlled over AT)");
  std::string response;

  // --- 6a) Power state (AT+CGNSSPWR?) --------------------------------------
  Serial.println(F("  > AT+CGNSSPWR?  (GNSS power state)"));
  if (at.send("AT+CGNSSPWR?", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    report.gnss_power_state = parsePowerState(response);
    if (report.gnss_power_state == Tri::Yes) {
      Serial.println(F("    GNSS reports: powered ON."));
    } else if (report.gnss_power_state == Tri::No) {
      Serial.println(F("    GNSS reports: powered OFF."));
    } else {
      Serial.println(F("    power-state line present but not understood -> UNKNOWN."));
      printLines(response);
    }
  } else {
    report.gnss_power_state = Tri::Unknown;
    Serial.print(F("    power-state query did not return OK "));
    printFailure("", at);
    if (!response.empty()) {
      printLines(response);
    }
    logger::note("This is UNCERTAIN, not proof that GNSS is unsupported.");
  }

  if (at.desynchronized()) {
    return;  // caller reports the remaining checks as SKIP
  }

  // --- 6b) Power on if needed (AT+CGNSSPWR=1) ------------------------------
  if (report.gnss_power_state == Tri::Yes) {
    report.gnss_power = Tri::Yes;
    Serial.println(F("  GNSS already powered; AT+CGNSSPWR=1 not needed."));
  } else {
    Serial.println(F("  > AT+CGNSSPWR=1  (power on GNSS)"));
    if (at.send("AT+CGNSSPWR=1", response, appcfg::AT_TIMEOUT_POWER_MS, 1)) {
      report.gnss_power = Tri::Yes;
      printLines(response);  // typically "+CGNSSPWR: READY!"
    } else {
      report.gnss_power = Tri::Unknown;
      Serial.print(F("    command did not return OK "));
      printFailure("", at);
      if (!response.empty()) {
        printLines(response);
      }
      logger::note("ERROR/UNCERTAIN -- this does NOT prove GNSS is unsupported.");
      logger::note("The command may be absent in this firmware, or the module was busy.");
    }
  }

  if (at.desynchronized()) {
    return;
  }

  // The single 10-minute search budget starts NOW: GNSS has just been powered
  // on (or was already on). Every GNSS query below -- including the bounded
  // fix search at the end -- shares this one deadline.
  const uint32_t gnssStartMs = millis();

  // --- 6c) AT+CGPSINFO: support and fix, kept separate ---------------------
  (void)queryCgpsInfo(at, report);

  if (at.desynchronized()) {
    return;
  }

  // --- 6d) AT+CGNSSINFO: a DIFFERENT command, reported separately ----------
  (void)queryCgnssInfo(at, report);

  if (at.desynchronized()) {
    return;
  }

  // --- 6e) Route NMEA to the ESP32 UART (AT+CGNSSPORTSWITCH=0,1) -----------
  // Done BEFORE starting the stream so the sentences reach THIS UART. A
  // rejected/unsupported command is UNKNOWN (never a false PASS) and the
  // sequence continues safely.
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

      if (summary.satellitesInViewValid) {
        Serial.print(F("    satellites in view: "));
        Serial.println(summary.satellitesInView);
      } else {
        Serial.println(F("    satellites in view: not reported"));
      }
      if (summary.satellitesUsedValid) {
        Serial.print(F("    satellites used for a fix: "));
        Serial.println(summary.satellitesUsed);
      }
      Serial.print(F("    NMEA fix: "));
      Serial.println(summary.fix ? F("yes")
                                 : F("no (sentences flow, but no position fix)"));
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

// Explicit result of the long, bounded GNSS fix search (<= 10 min from GNSS
// power-on). A search that never ran because a fix already existed is SKIP; a
// search that ran is PASS only on a validated fix, otherwise UNKNOWN -- never a
// false FAIL, because the satellite simply did not deliver a fix in the window.
void summaryGnssSearch(const Report& report) {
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

  // If sync was lost, nothing after this point was measured. Everything is
  // reported as SKIP -- never as FAIL (nothing failed) and never as a PASS that
  // could have come from a late answer.
  if (report.at_desynced) {
    const std::string reason =
        "not measured: AT channel desynchronised (restart the device)";
    summaryLine("Modem & firmware info", Outcome::Skip, reason);
    summaryLine("IMEI read (AT+CGSN)", Outcome::Skip, reason);
    summaryLine("SIM ready", Outcome::Skip, reason);
    summaryLine("Network registration", Outcome::Skip, reason);
    summaryLine("Operator (AT+COPS?)", Outcome::Skip, reason);
    summaryLine("Signal (AT+CSQ)", Outcome::Skip, reason);
    summaryLine("GNSS power state (AT+CGNSSPWR?)", Outcome::Skip, reason);
    summaryLine("GNSS power on (AT+CGNSSPWR=1)", Outcome::Skip, reason);
    summaryLine("GNSS NMEA port routing (AT+CGNSSPORTSWITCH=0,1)", Outcome::Skip, reason);
    summaryLine("GNSS fix (AT+CGPSINFO)", Outcome::Skip, reason);
    summaryLine("GNSS fix (AT+CGNSSINFO)", Outcome::Skip, reason);
    summaryLine("GNSS NMEA stream (AT+CGNSSTST)", Outcome::Skip, reason);
    summaryLine("GNSS NMEA fix", Outcome::Skip, reason);
    summaryLine("GNSS 10-min fix search", Outcome::Skip, reason);

    Serial.println();
    logger::note("AT channel lost synchronisation: no further command was sent, because a");
    logger::note("late answer from a previous command could be mistaken for the new result.");
    logger::note("Waiting for silence is NOT a guarantee of synchronisation.");
    logger::note("ACTION REQUIRED: restart (power-cycle) the board, then run the diagnostics again.");
    Serial.println();
    printSummaryLegend();
    return;
  }
  summaryLine("Modem & firmware info", report.modem_info_ok ? Outcome::Pass : Outcome::Fail,
              "ATI / CGMI / CGMM / CGMR not answered");
  summaryLine("IMEI read (AT+CGSN)", report.imei_ok ? Outcome::Pass : Outcome::Fail,
              "no valid 15-digit IMEI returned");
  summaryLine("SIM ready", report.sim_ok ? Outcome::Pass : Outcome::Fail,
              report.sim_pin_required ? "SIM PIN required (not attempted on purpose)"
                                      : "SIM not ready");

  // Registration: the real status, kept apart from "the query worked".
  if (!report.any_registration_parsed() && !report.any_registered()) {
    summaryLine("Network registration", Outcome::Skip,
                "not queried / no numeric status reported");
  } else if (report.any_registered()) {
    summaryLine("Network registration", Outcome::Pass, registrationSummary(report));
  } else {
    summaryLine("Network registration", Outcome::Fail, registrationSummary(report));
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

  summaryLine("GNSS power state (AT+CGNSSPWR?)", outcomeFromTri(report.gnss_power_state),
              "power state not understood / not reported");
  summaryLine("GNSS power on (AT+CGNSSPWR=1)", outcomeFromTri(report.gnss_power),
              "command errored -> support UNKNOWN (not 'unsupported')");
  // AT+CGNSSPORTSWITCH=0,1 routes NMEA BEFORE AT+CGNSSTST=1. A rejected command
  // is reported as UNKNOWN, never as a false PASS.
  summaryLine("GNSS NMEA port routing (AT+CGNSSPORTSWITCH=0,1)",
              outcomeFromTri(report.gnss_portswitch),
              "command errored -> routing UNKNOWN (not a false PASS)");
  summaryLine("GNSS fix (AT+CGPSINFO)", outcomeFromTri(report.cgpsinfo_fix),
              report.cgpsinfo_reason.empty() ? "no validated fix" : report.cgpsinfo_reason);
  summaryLine("GNSS fix (AT+CGNSSINFO)", outcomeFromTri(report.cgnssinfo_fix),
              report.cgnssinfo_reason.empty() ? "no validated fix"
                                              : report.cgnssinfo_reason);
  summaryLine("GNSS NMEA stream (AT+CGNSSTST)", outcomeFromTri(report.nmea_stream),
              "no recognised NMEA sentence within the bounded window");
  summaryLine("GNSS NMEA fix", outcomeFromTri(report.nmea_fix),
              "sentences seen but no position fix");
  summaryGnssSearch(report);

  // Raw NMEA evidence is printed even on a PASS, so the satellite picture is
  // visible exactly when it matters most (no fix).
  std::string nmeaEvidence("GGA=");
  nmeaEvidence += shortYesNo(report.nmea_saw_gga);
  nmeaEvidence += " GSV=";
  nmeaEvidence += shortYesNo(report.nmea_saw_gsv);
  nmeaEvidence += " RMC=";
  nmeaEvidence += shortYesNo(report.nmea_saw_rmc);
  if (report.nmea_satellites_in_view >= 0) {
    nmeaEvidence += "  in-view=" + std::to_string(report.nmea_satellites_in_view);
  }
  if (report.nmea_satellites_used >= 0) {
    nmeaEvidence += "  used=" + std::to_string(report.nmea_satellites_used);
  }
  Serial.print(F("  [evidence] NMEA: "));
  Serial.println(nmeaEvidence.c_str());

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

  report.modem_info_ok = runModemInfo(at);
  if (channelLostSync(at, report)) {
    return;
  }

  report.imei_ok = runImei(at);
  if (channelLostSync(at, report)) {
    return;
  }

  runSim(at, report);
  if (channelLostSync(at, report)) {
    return;
  }

  runNetwork(at, report);
  if (channelLostSync(at, report)) {
    return;
  }

  runGnss(at, report);
  (void)channelLostSync(at, report);
}

}  // namespace diag
