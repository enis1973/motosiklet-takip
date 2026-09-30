#include "diagnostics.h"

#include "config.h"
#include "logger.h"

namespace diag {

// ===========================================================================
// Small parsing helpers
// ===========================================================================

// Print every non-empty line of a response, prefixed for readability.
static void printLines(const String& response, const char* indent = "    ") {
  int start = 0;
  const int len = (int)response.length();
  while (start < len) {
    int end = response.indexOf('\n', start);
    if (end < 0) {
      end = len;
    }
    String line = response.substring(start, end);
    line.trim();
    if (line.length() > 0) {
      Serial.print(indent);
      Serial.println(line);
    }
    start = end + 1;
  }
}

// Return the first line that contains `token` (trimmed), or "" when absent.
static String lineWithToken(const String& response, const char* token) {
  const int idx = response.indexOf(token);
  if (idx < 0) {
    return String();
  }
  int end = response.indexOf('\n', idx);
  if (end < 0) {
    end = response.length();
  }
  String line = response.substring(idx, end);
  line.trim();
  return line;
}

// Return the first purely numeric line within [minLen, maxLen] digits, or "".
static String firstNumericLine(const String& response, size_t minLen, size_t maxLen) {
  int start = 0;
  const int len = (int)response.length();
  while (start < len) {
    int end = response.indexOf('\n', start);
    if (end < 0) {
      end = len;
    }
    String line = response.substring(start, end);
    line.trim();
    if (line.length() >= minLen && line.length() <= maxLen) {
      bool allDigits = true;
      for (size_t i = 0; i < line.length(); ++i) {
        if (!isDigit((unsigned char)line[i])) {
          allDigits = false;
          break;
        }
      }
      if (allDigits) {
        return line;
      }
    }
    start = end + 1;
  }
  return String();
}

// Decode the <stat> field of AT+CREG? / AT+CGREG? / AT+CEREG?.
static String regStatText(const String& value) {
  const int v = value.toInt();
  switch (v) {
    case 0: return String(F("not registered, not searching"));
    case 1: return String(F("registered (home network)"));
    case 2: return String(F("searching for operator"));
    case 3: return String(F("registration denied"));
    case 4: return String(F("unknown"));
    case 5: return String(F("registered (roaming)"));
    default: return String(F("unexpected value ")) + value;
  }
}

// Decode the +CSQ answer into a human friendly signal report.
static void reportSignal(const String& response) {
  const String line = lineWithToken(response, "+CSQ:");
  if (line.length() == 0) {
    logger::note("No +CSQ answer received.");
    return;
  }
  String payload = line.substring(line.indexOf(':') + 1);
  payload.trim();

  int comma = payload.indexOf(',');
  String rssiStr = (comma >= 0) ? payload.substring(0, comma) : payload;
  rssiStr.trim();

  Serial.print(F("  Raw  : "));
  Serial.println(payload);

  if (rssiStr == "99") {
    logger::note("RSSI unknown (99): the modem is not attached yet.");
    return;
  }
  const int rssi = rssiStr.toInt();
  const int dBm = -113 + 2 * rssi;
  Serial.print(F("  RSSI : "));
  Serial.print(rssi);
  Serial.print(F("/31  (~"));
  Serial.print(dBm);
  Serial.println(F(" dBm)"));
}

// Query and decode one registration-command.
static void reportRegistration(AtClient& at,
                               const char* command,
                               const char* token,
                               const char* label) {
  String response;
  Serial.print(F("  > "));
  Serial.print(command);
  Serial.print(F("  ("));
  Serial.print(label);
  Serial.println(F(")"));
  if (!at.send(command, response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    Serial.print(F("    no OK/answer: "));
    Serial.println(at.lastError());
    return;
  }
  const String line = lineWithToken(response, token);
  if (line.length() == 0) {
    logger::note("Command answered but did not report a registration status.");
    return;
  }
  String payload = line.substring(line.indexOf(':') + 1);
  payload.trim();
  int comma = payload.indexOf(',');
  String stat = (comma >= 0) ? payload.substring(comma + 1) : payload;
  stat.trim();
  Serial.print(F("    "));
  Serial.print(stat);
  Serial.print(F("  ->  "));
  Serial.println(regStatText(stat));
}

// ===========================================================================
// 1) Modem AT link
// ===========================================================================
static bool runAtHandshake(AtClient& at) {
  logger::section("1) Modem AT communication");
  String response;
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
      String echo;
      at.send("ATE0", echo, appcfg::AT_TIMEOUT_SHORT_MS, 1);
      return true;
    }
    delay(appcfg::MODEM_WAKEUP_DELAY_MS);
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
static bool runModemInfo(AtClient& at) {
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
    String response;
    Serial.print(F("  > "));
    Serial.print(item.command);
    Serial.print(F("  ("));
    Serial.print(item.label);
    Serial.println(F(")"));
    if (at.send(item.command, response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
      printLines(response);
      anyOk = true;
    } else {
      Serial.print(F("    failed: "));
      Serial.println(at.lastError());
    }
  }
  if (!anyOk) {
    logger::note("No modem identity could be read (ATI/CGMI/CGMM/CGMR).");
  }
  return anyOk;
}

// ===========================================================================
// 3) IMEI (read-only, AT+CGSN only)
// ===========================================================================
static bool runImei(AtClient& at) {
  logger::section("3) IMEI (read-only, AT+CGSN)");
  String response;
  if (!at.send("AT+CGSN", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    Serial.print(F("  Failed: "));
    Serial.println(at.lastError());
    return false;
  }

  const String imei = firstNumericLine(response, 14, 16);
  if (imei.length() == 0) {
    logger::note("No IMEI value found in the response:");
    printLines(response);
    return false;
  }

  Serial.print(F("  IMEI: "));
  Serial.println(appcfg::REVEAL_IMEI_IN_LOG ? imei : logger::maskIdent(imei));
  if (!appcfg::REVEAL_IMEI_IN_LOG) {
    logger::note("IMEI masked on purpose (set appcfg::REVEAL_IMEI_IN_LOG only for a local session).");
  }
  logger::note("Read-only: the firmware never writes/changes the IMEI (AT+SIMEI is not used).");
  return true;
}

// ===========================================================================
// 4) SIM status
// ===========================================================================
static void runSim(AtClient& at, Report& report) {
  logger::section("4) SIM status (AT+CPIN?)");
  String response;
  if (!at.send("AT+CPIN?", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    if (response.indexOf("+CME ERROR: 10") >= 0) {
      logger::note("CME ERROR 10: SIM not inserted.");
    } else if (response.indexOf("+CME ERROR: 13") >= 0) {
      logger::note("CME ERROR 13: SIM failure.");
    } else if (response.length() > 0) {
      logger::note("Modem answered with an error:");
      printLines(response);
    } else {
      Serial.print(F("  No answer: "));
      Serial.println(at.lastError());
    }
    report.sim_ok = false;
    return;
  }

  const String line = lineWithToken(response, "+CPIN:");
  if (line.length() == 0) {
    logger::note("No +CPIN: line in the answer:");
    printLines(response);
    report.sim_ok = false;
    return;
  }

  String state = line.substring(line.indexOf(':') + 1);
  state.trim();
  Serial.print(F("  State: "));
  Serial.println(state);

  if (state.equalsIgnoreCase("READY")) {
    report.sim_ok = true;
    logger::note("SIM ready, no PIN lock.");
  } else if (state.indexOf("SIM PIN") >= 0) {
    report.sim_pin_required = true;
    report.sim_ok = false;
    logger::note("SIM PIN is required. The firmware will NOT try any PIN (by design).");
    logger::note("Unlock the SIM on a phone/PC first, or remove the PIN with the carrier.");
  } else if (state.indexOf("SIM PUK") >= 0) {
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
static bool runNetwork(AtClient& at) {
  logger::section("5) Network registration and signal");

  reportRegistration(at, "AT+CREG?", "+CREG:", "circuit-switched registration");
  reportRegistration(at, "AT+CGREG?", "+CGREG:", "packet-switched registration");
  reportRegistration(at, "AT+CEREG?", "+CEREG:", "EPS registration");

  String response;
  Serial.println(F("  > AT+COPS?  (operator)"));
  if (at.send("AT+COPS?", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    printLines(response);
  } else {
    Serial.print(F("    failed: "));
    Serial.println(at.lastError());
  }

  Serial.println(F("  > AT+CSQ  (signal quality)"));
  if (at.send("AT+CSQ", response, appcfg::AT_TIMEOUT_CMD_MS, appcfg::AT_MAX_RETRIES)) {
    reportSignal(response);
  } else {
    Serial.print(F("    failed: "));
    Serial.println(at.lastError());
  }
  return true;
}

// ===========================================================================
// 6) GNSS (integrated in the A7670E, AT controlled)
// ===========================================================================
static void runGnss(AtClient& at, Report& report) {
  logger::section("6) GNSS (integrated in the A7670E, controlled over AT)");

  String response;
  Serial.println(F("  > AT+CGNSSPWR=1  (power on GNSS)"));
  if (!at.send("AT+CGNSSPWR=1", response, appcfg::AT_TIMEOUT_POWER_MS, 1)) {
    Serial.print(F("    not accepted: "));
    Serial.println(at.lastError());
    printLines(response);
    logger::note("AT+CGNSSPWR was not accepted by this module/firmware.");
    logger::note("Reference: A76XX Series GNSS Application Note V1.03, section 5.");
    report.gnss_supported = false;
    return;
  }
  report.gnss_supported = true;
  printLines(response);  // typically "+CGNSSPWR: READY!"

  Serial.println(F("  GNSS powered on. Polling for a fix (first outdoor fix can take ~1 minute)."));
  logger::note("Raw NMEA streaming is intentionally NOT enabled, so the AT channel stays clean.");

  for (uint8_t attempt = 1; attempt <= appcfg::GNSS_FIX_ATTEMPTS; ++attempt) {
    Serial.print(F("  Fix attempt "));
    Serial.print(attempt);
    Serial.print('/');
    Serial.print(appcfg::GNSS_FIX_ATTEMPTS);

    if (at.send("AT+CGPSINFO", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
      const String line = lineWithToken(response, "+CGPSINFO:");
      String payload = (line.length() > 0) ? line.substring(line.indexOf(':') + 1) : String();
      payload.trim();

      bool hasFix = false;
      for (size_t i = 0; i < payload.length(); ++i) {
        if (isDigit((unsigned char)payload[i])) {
          hasFix = true;
          break;
        }
      }

      if (hasFix) {
        Serial.println(F("  -> FIX"));
        Serial.print(F("    +CGPSINFO:"));
        Serial.println(payload);
        report.gnss_fix = true;
        break;
      }
      Serial.println(F("  -> no fix yet"));
    } else {
      Serial.print(F("  -> query failed ("));
      Serial.print(at.lastError());
      Serial.println(F(")"));
    }
    delay(appcfg::GNSS_FIX_INTERVAL_MS);
  }

  // Optional multi-constellation report (ignored when unsupported).
  if (at.send("AT+CGNSSINFO", response, appcfg::AT_TIMEOUT_CMD_MS, 1)) {
    const String line = lineWithToken(response, "+CGNSSINFO:");
    if (line.length() > 0) {
      Serial.print(F("  +CGNSSINFO:"));
      Serial.println(line.substring(line.indexOf(':') + 1));
    }
  }

  if (!report.gnss_fix) {
    logger::note("No fix during the bounded wait. Common causes:");
    logger::note("- GNSS antenna not connected to the IPEX1 GNSS connector.");
    logger::note("- Indoors: GNSS needs an open-sky view (try a balcony / outdoors).");
    logger::note("The firmware waits a bounded time only; it never blocks forever.");
  }
}

// ===========================================================================
// Summary
// ===========================================================================
static void summaryLine(const char* name, bool ok, const char* reason) {
  if (ok) {
    Serial.print(F("  [PASS] "));
  } else {
    Serial.print(F("  [FAIL] "));
  }
  Serial.print(name);
  if (!ok && reason != nullptr && reason[0] != '\0') {
    Serial.print(F(" -- "));
    Serial.print(reason);
  }
  Serial.println();
}

void printSummary(const Report& report) {
  logger::section("Summary");
  summaryLine("Modem AT communication", report.at_ok,
              "no reply to AT; check the 4G DIP switch / power / wiring");
  summaryLine("Modem & firmware info", report.modem_info_ok,
              "ATI / CGMI / CGMM / CGMR not answered");
  summaryLine("IMEI read (AT+CGSN)", report.imei_ok, "no IMEI returned");
  summaryLine("SIM ready", report.sim_ok,
              report.sim_pin_required ? "SIM PIN required (not attempted on purpose)"
                                      : "SIM not ready");
  summaryLine("GNSS supported", report.gnss_supported, "AT+CGNSSPWR not accepted");
  summaryLine("GNSS fix", report.gnss_fix, "no fix within the bounded wait");

  Serial.println();
  logger::note("Reminder: this firmware is diagnostics only.");
  logger::note("Not implemented on purpose: IMEI writing, HTTP/Traccar upload,");
  logger::note("relay control, engine cut-off and any free-form AT console.");
  logger::note("See docs/device-test-checklist.md to record the results on real hardware.");
}

// ===========================================================================
// Orchestration
// ===========================================================================
void runAll(AtClient& at, Report& report) {
  at.begin();
  delay(200);

  report.at_ok = runAtHandshake(at);
  if (!report.at_ok) {
    logger::note("Stopping early: without an AT link the remaining checks would be noise.");
    return;
  }

  report.modem_info_ok = runModemInfo(at);
  report.imei_ok = runImei(at);
  runSim(at, report);
  runNetwork(at);
  runGnss(at, report);
}

}  // namespace diag
