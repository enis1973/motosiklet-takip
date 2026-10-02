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
// ===========================================================================
void runGnss(AtClient& at, Report& report) {
  logger::section("6) GNSS (integrated in the A7670E, controlled over AT)");

  std::string response;
  Serial.println(F("  > AT+CGNSSPWR=1  (power on GNSS)"));

  if (!at.send("AT+CGNSSPWR=1", response, appcfg::AT_TIMEOUT_POWER_MS, 1)) {
    // ERROR / UNCERTAIN. Explicitly NOT "GNSS is unsupported".
    report.gnss_power = Tri::Unknown;
    Serial.print(F("    command did not return OK "));
    printFailure("", at);
    if (!response.empty()) {
      printLines(response);
    }
    logger::note("This is an ERROR/UNCERTAIN result -- it does NOT prove that GNSS");
    logger::note("is unsupported. Possibilities: the command is not implemented in");
    logger::note("this firmware build, OR the module was busy/not ready.");
    logger::note("GNSS support and fix status therefore stay UNKNOWN.");
    return;
  }

  report.gnss_power = Tri::Yes;
  printLines(response);  // typically "+CGNSSPWR: READY!"

  Serial.println(F("  GNSS powered on. Polling for a fix (first outdoor fix can take ~1 minute)."));
  logger::note("Raw NMEA streaming is intentionally NOT enabled, so the AT channel stays clean.");

  bool sawWellFormedNoFix = false;
  bool sawMalformed = false;
  bool sawMissingLine = false;
  bool sawQueryFailure = false;
  std::string malformedReason;

  for (uint8_t attempt = 1; attempt <= appcfg::GNSS_FIX_ATTEMPTS; ++attempt) {
    Serial.print(F("  Fix attempt "));
    Serial.print(attempt);
    Serial.print('/');
    Serial.print(appcfg::GNSS_FIX_ATTEMPTS);
    Serial.print(F("  "));

    if (!at.send("AT+CGPSINFO", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
      sawQueryFailure = true;
      Serial.print(F("-> query failed "));
      printFailure("", at);
    } else {
      parsers::GnssFix fix;
      const GnssResult result = parsers::parseCgpsInfo(response, fix);

      switch (result) {
        case GnssResult::Ok:
          report.gnss_fix = Tri::Yes;
          report.gnss_fix_reason.clear();
          Serial.println(F("-> FIX (validated)"));
          Serial.print(F("    lat "));
          Serial.print(fix.latitude, 6);
          Serial.print(F("   lon "));
          Serial.println(fix.longitude, 6);
          Serial.print(F("    "));
          Serial.print(fix.ns);
          Serial.print(F(" / "));
          Serial.print(fix.ew);
          // Optional measurements are printed as "unknown" unless their own
          // validity flag is set: an absent/broken field must never be shown as
          // a real 0. A genuine 0 (e.g. a stationary bike) is still shown as 0.
          Serial.print(F("   alt "));
          if (fix.altitudeValid) {
            Serial.print(fix.altitude, 1);
            Serial.print(F(" m"));
          } else {
            Serial.print(F("unknown"));
          }
          Serial.print(F("   speed "));
          if (fix.speedValid) {
            Serial.print(fix.speedKmh, 1);
            Serial.print(F(" km/h"));
          } else {
            Serial.print(F("unknown"));
          }
          Serial.print(F("   course "));
          if (fix.courseValid) {
            Serial.print(fix.courseDeg, 1);
            Serial.print(F(" deg"));
          } else {
            Serial.print(F("unknown"));
          }
          Serial.println();
          break;

        case GnssResult::NoFix:
          sawWellFormedNoFix = true;
          Serial.println(F("-> no fix yet (well-formed, all fields empty)"));
          break;

        case GnssResult::Malformed:
          sawMalformed = true;
          if (malformedReason.empty()) {
            malformedReason = fix.reason;
          }
          Serial.print(F("-> MALFORMED data, not a fix ("));
          Serial.print(fix.reason.c_str());
          Serial.println(F(")"));
          printLines(response);
          break;

        case GnssResult::Missing:
          sawMissingLine = true;
          Serial.println(F("-> no +CGPSINFO line in the answer"));
          printLines(response);
          break;
      }

      if (report.gnss_fix == Tri::Yes) {
        break;
      }
    }

    if (attempt < appcfg::GNSS_FIX_ATTEMPTS) {
      delay(appcfg::GNSS_FIX_INTERVAL_MS);
    }
  }

  // Optional multi-constellation report (informational only; never a fix).
  if (report.gnss_fix != Tri::Yes &&
      at.send("AT+CGNSSINFO", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    std::string line;
    if (parsers::findLine(response, "+CGNSSINFO:", line)) {
      const size_t colon = line.find(':');
      Serial.print(F("  +CGNSSINFO: "));
      Serial.println((colon == std::string::npos)
                         ? std::string().c_str()
                         : redact(parsers::trim(line.substr(colon + 1))).c_str());
    }
  }

  if (report.gnss_fix == Tri::Yes) {
    return;
  }

  // Derive the honest non-fix outcome from what we actually observed.
  if (sawMalformed) {
    report.gnss_fix = Tri::No;
    report.gnss_fix_reason = "malformed +CGPSINFO data: " + malformedReason;
    logger::note("Rejected malformed GNSS data -- it is NOT reported as a fix.");
  } else if (sawWellFormedNoFix) {
    report.gnss_fix = Tri::No;
    report.gnss_fix_reason = "no fix within the bounded wait";
  } else if (sawMissingLine) {
    report.gnss_fix = Tri::Unknown;
    report.gnss_fix_reason = "+CGPSINFO answers carried no fix line; support uncertain";
    logger::note("The +CGPSINFO answer had no fix line: support is UNCERTAIN,");
    logger::note("which is reported separately from an actual error.");
  } else if (sawQueryFailure) {
    report.gnss_fix = Tri::Unknown;
    report.gnss_fix_reason = "CGPSINFO queries did not return OK";
  } else {
    report.gnss_fix = Tri::Unknown;
    report.gnss_fix_reason = "no usable +CGPSINFO answer";
  }

  if (report.gnss_fix == Tri::No) {
    logger::note("No fix during the bounded wait. Common causes:");
    logger::note("- GNSS antenna not connected to the IPEX1 GNSS connector.");
    logger::note("- Indoors: GNSS needs an open-sky view (try a balcony / outdoors).");
    logger::note("The firmware waits a bounded time only; it never blocks forever.");
  }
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
    summaryLine("GNSS power (AT+CGNSSPWR=1)", Outcome::Skip, reason);
    summaryLine("GNSS fix (AT+CGPSINFO)", Outcome::Skip, reason);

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

  summaryLine("GNSS power (AT+CGNSSPWR=1)", outcomeFromTri(report.gnss_power),
              "command errored -> support UNKNOWN (not 'unsupported')");
  summaryLine("GNSS fix (AT+CGPSINFO)", outcomeFromTri(report.gnss_fix),
              report.gnss_fix_reason.empty() ? "no validated fix" : report.gnss_fix_reason);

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
