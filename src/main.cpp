// ---------------------------------------------------------------------------
// Motorcycle tracker - FIRST RELEASE (diagnostics only)
// Target board : Waveshare ESP32-S3-A7670E-4G (ESP32-S3R8 + A7670E Cat-1 4G)
// Framework    : Arduino (PlatformIO)
//
// What this sketch does:
//   * verifies the AT link with the A7670E modem
//   * reads modem/firmware information
//   * reads the IMEI (read-only, AT+CGSN) and masks it in the log
//   * reports SIM status (and clearly flags a required PIN without trying it)
//   * reports network registration and signal level
//   * reads the packet-data / PDP context state READ-ONLY (AT+CGATT?, AT+CGDCONT?,
//     AT+CGACT?, AT+CNACT?): no APN is written, no context is activated/
//     deactivated, and no ping/DNS/MQTT/Traccar connection is opened. APN values
//     and assigned IP addresses are masked
//   * when (and only when) the modem is attached and a PDP context is active, runs
//     ONE bounded HTTP GET to a fixed public URL and reports ONLY the status code
//     and the response length -- the HTTP response body is not read from the modem
//     or printed by the ESP32, and no user data is sent; AT+HTTPTERM is always
//     sent afterwards
//   * investigates GNSS in a bounded way: reads the GNSS power state, powers on
//     if needed, queries AT+CGPSINFO and AT+CGNSSINFO separately, then listens
//     to raw NMEA (AT+CGNSSTST) for at most 30 s and ALWAYS stops it again.
//     If still no fix, GNSS stays on and both commands are re-queried in a
//     bounded search (<= 20 rounds, <= 10 min from GNSS power-on). Only fix
//     status and satellite counts are reported -- coordinates are never logged
//     (masked by omission).
//   * runs a READ-ONLY GNSS antenna/signal stage (AT+CVAUXS?, AT+CVAUXV?,
//     AT+CGNSSMODE?, AT+CGNSSNMEA?, AT+CGPSNMEARATE?) and reports signal strength
//     (max/avg C/N0, how many satellites carry a signal) and per-constellation
//     satellite counts; it writes nothing and keeps no coordinates
//   * prints a clear Pass/Fail/Skip/Unknown summary with error explanations
//
// What this sketch deliberately does NOT do:
//   * write/clone the IMEI (AT+SIMEI is never used)
//   * expose an interactive "free AT" console
//   * store any API key, password or SIM PIN in the source
//   * send data to Traccar/HTTP, drive relays or stop an engine
//
// Verified pins, board revisions (V1/V2) and source URLs:
//   see docs/hardware-verification.md
// ---------------------------------------------------------------------------

#include <Arduino.h>

#include <ctime>

#include "arduino_at_stream.h"
#include "at_client.h"
#include "config.h"
#include "diagnostics.h"
#include "https_test.h"
#include "isrg_root_x2_pem.h"
#include "logger.h"
#include "parsers.h"
#include "time_feed.h"
#include "tls_context.h"

// UART1 is dedicated to the A7670E modem (GPIO17 / GPIO18 - see config.h).
// Pins/baud are unchanged by this revision.
static HardwareSerial ModemSerial(1);

static ArduinoUartStream modemStream(ModemSerial,
                                     appcfg::MODEM_UART_RX_PIN,
                                     appcfg::MODEM_UART_TX_PIN,
                                     appcfg::MODEM_UART_BAUD);

// The AT client is clock-injected so the exact same logic can be exercised by
// the hardware-free host tests (test/test_at_client).
static uint32_t nowMs() { return static_cast<uint32_t>(millis()); }
static void delayMs(uint32_t ms) { delay(ms); }

static at::Limits makeLimits() {
  at::Limits limits;
  limits.maxLineBytes = appcfg::AT_LINE_MAX_BYTES;
  limits.maxResponseBytes = appcfg::AT_RESPONSE_MAX_BYTES;
  limits.silenceMs = appcfg::AT_LINE_SILENCE_MS;
  limits.silenceMaxWaitMs = appcfg::AT_LINE_SILENCE_MAX_MS;
  limits.retryCap = appcfg::AT_RETRY_CAP;
  return limits;
}

static AtClient atModem(modemStream, nowMs, delayMs, makeLimits());

static void printEnvironment() {
  logger::banner("MOTORCYCLE TRACKER - MODEM DIAGNOSTICS (diagnostics-only release)");

  logger::section("Build / chip information");
  Serial.print(F("  Chip       : "));
  Serial.println(ESP.getChipModel());
  Serial.print(F("  Revision   : "));
  Serial.println(ESP.getChipRevision());
  Serial.print(F("  Cores      : "));
  Serial.println(ESP.getChipCores());
  Serial.print(F("  CPU freq   : "));
  Serial.print(ESP.getCpuFreqMHz());
  Serial.println(F(" MHz"));
  Serial.print(F("  Flash size : "));
  Serial.print(ESP.getFlashChipSize() / (1024UL * 1024UL));
  Serial.println(F(" MB"));
  Serial.print(F("  Arduino SDK: "));
  Serial.println(ESP.getSdkVersion());

  logger::section("Configured modem link (see docs/hardware-verification.md)");
  Serial.print(F("  UART       : RX=GPIO"));
  Serial.print(appcfg::MODEM_UART_RX_PIN);
  Serial.print(F("  TX=GPIO"));
  Serial.print(appcfg::MODEM_UART_TX_PIN);
  Serial.print(F("  @ "));
  Serial.print(appcfg::MODEM_UART_BAUD);
  Serial.println(F(" 8N1"));
  Serial.println(F("  Modem power: not driven in software (use the \"4G\" DIP switch)."));
#if defined(DIAG_HTTPS_TEST) && DIAG_HTTPS_TEST
  Serial.println(F("  Scope      : bounded HTTPS reachability test (no position/ID sent)."));
#else
  Serial.println(F("  Scope      : diagnostics only (no tracking / HTTP / relay)."));
#endif
  Serial.println(F("  Scope note : PASS/FAIL/SKIP/UNKNOWN -- an unanswered check is"));
  Serial.println(F("               reported as SKIP or UNKNOWN, never as a false PASS."));
}

#if defined(DIAG_HTTPS_TEST) && DIAG_HTTPS_TEST
// --- Separate, opt-in HTTPS diagnostic (bounded; no position/device ID) -----
// Prints a short, URL-free stage log and a summary. It NEVER claims that the
// server certificate was verified: an HTTP 200 over https:// is transport
// reachability only, and the two statements are kept strictly apart.
static void httpsStage(void* /*ctx*/, const char* stage) {
  Serial.print(F("  [stage] "));
  Serial.println(stage);
}

static void printHttpsResult(const httpstest::Result& r) {
  logger::section("HTTPS diagnostic result (bounded, fixed URL, no data sent)");
  Serial.print(F("  AT handshake        : "));
  Serial.println(r.handshakeOk ? F("OK") : F("FAILED"));
  Serial.print(F("  Packet attach (RO)  : "));
  Serial.println(r.attached ? F("attached") : F("not attached / unknown"));
  Serial.print(F("  ACTIVE context (RO) : "));
  Serial.println(r.contextActive ? F("yes") : F("no / unknown"));
  Serial.print(F("  AT+HTTPINIT         : "));
  Serial.println(r.httpInitOk ? F("OK") : F("failed / not reached"));
  Serial.print(F("  URL set (https)     : "));
  Serial.println(r.urlSetOk ? F("OK") : F("failed / not reached"));
  Serial.print(F("  AT+HTTPACTION       : "));
  Serial.println(r.actionAccepted ? F("accepted") : F("not accepted"));
  Serial.print(F("  +HTTPACTION URC     : "));
  Serial.println(r.parsed ? F("parsed")
                           : (r.urcSeen ? F("seen but unusable") : F("not seen")));
  Serial.print(F("  HTTP status code    : "));
  if (r.parsed) {
    Serial.println(r.status);
    Serial.print(F("  response length     : "));
    Serial.print(r.datalen);
    Serial.println(F(" bytes (body not read)"));
  } else {
    Serial.println(F("n/a (no status code)"));
  }
  Serial.print(F("  AT+HTTPTERM         : "));
  Serial.println(r.termOk ? F("OK")
                           : (r.termSent ? F("NOT confirmed") : F("not sent")));
  Serial.print(F("  Channel desync      : "));
  Serial.println(r.desynced ? F("YES (nothing sent afterwards)") : F("no"));

  logger::section("Result");
  Serial.print(F("  ["));
  Serial.print(httpstest::outcomeText(r.tlsTransport));
  Serial.print(F("] HTTPS round trip -- "));
  Serial.println(r.reason.c_str());

  Serial.println(F("  NOTE: TLS/HTTP reaching a status and CERTIFICATE verification are"));
  Serial.println(F("  reported SEPARATELY. An HTTP 200 over https:// does NOT prove that the"));
  Serial.println(F("  server certificate (CA chain + hostname) was verified by the modem."));
  Serial.println(F("  The exact A76XX HTTPS/SSL command and the CA setup must come from the"));
  Serial.println(F("  official A76XX AT manual and be confirmed on the device. Verification"));
  Serial.println(F("  was NOT disabled to force a pass."));
  if (r.desynced) {
    logger::note("AT channel lost synchronisation: restart (power-cycle) the device.");
  }
}

// Prints the read-only TLS precheck WITHOUT the URL and without any certificate
// contents. It never claims that the certificate was verified; it only shows the
// configuration the modem would use for the next HTTPS request.
static void printTlsPrecheck(const httpstest::TlsPrecheck& p) {
  logger::section("READ-ONLY TLS precheck (A76XX AT manual, chapter 19)");
  Serial.println(F("  Commands sent : AT+CSSLCFG=0, AT+CCLK?, AT+CCERTLIST (read only)"));
  Serial.print(F("  AT handshake  : "));
  Serial.println(p.handshakeOk ? F("OK") : F("FAILED"));

  Serial.println(F("  -- AT+CSSLCFG=0 : default TLS context --"));
  Serial.print(F("  read OK       : "));
  Serial.println(p.sslcfgRead ? F("yes") : F("no"));
  Serial.print(F("  context index : "));
  Serial.println(p.contextIndex);
  Serial.print(F("  TLS version   : "));
  if (p.sslversion >= 0) {
    Serial.print(p.sslversion);
    Serial.print(F(" ("));
    Serial.print(parsers::sslVersionText(p.sslversion));
    Serial.println(F(")"));
  } else {
    Serial.println(F("unknown"));
  }
  Serial.print(F("  authmode      : "));
  if (p.authmode >= 0) {
    Serial.print(p.authmode);
    Serial.print(F(" ("));
    Serial.print(parsers::sslAuthModeText(p.authmode));
    Serial.println(F(")"));
  } else {
    Serial.println(F("unknown"));
  }
  Serial.print(F("  ignorelocaltime: "));
  if (p.ignorelocaltime < 0) {
    Serial.println(F("unknown"));
  } else if (p.ignorelocaltime == 0) {
    Serial.println(F("0 (certificate validity checked against the modem clock)"));
  } else {
    Serial.println(F("1 (clock check ignored)"));
  }
  Serial.print(F("  negotiatetime : "));
  if (p.negotiatetime < 0) {
    Serial.println(F("unknown"));
  } else {
    Serial.print(p.negotiatetime);
    Serial.println(F(" s"));
  }
  Serial.print(F("  CA assigned   : "));
  if (!p.sslcfgParsed) {
    Serial.println(F("unknown"));
  } else if (p.caAssigned) {
    Serial.print(F("yes ("));
    Serial.print(p.caFile.c_str());
    Serial.println(F(")"));
  } else {
    Serial.println(F("no (none assigned)"));
  }
  Serial.print(F("  SNI enabled   : "));
  if (p.enableSni < 0) {
    Serial.println(F("unknown"));
  } else {
    Serial.println(p.enableSni == 1 ? F("1 (on)") : F("0 (off)"));
  }

  Serial.println(F("  -- AT+CCLK? : modem clock --"));
  Serial.print(F("  read OK       : "));
  Serial.println(p.clockRead ? F("yes") : F("no"));
  Serial.print(F("  clock         : "));
  if (p.clock.empty()) {
    Serial.println(F("(unreadable)"));
  } else {
    Serial.println(p.clock.c_str());
  }
  if (p.clockParsed && p.clockLooksUnset) {
    Serial.println(F("  note          : year 80 / 00:00:00 -> the clock looks UNSET"));
  }

  Serial.println(F("  -- AT+CCERTLIST : stored certificates --"));
  Serial.print(F("  read OK       : "));
  Serial.println(p.certListRead ? F("yes") : F("no"));
  Serial.print(F("  certificate files: "));
  Serial.println(static_cast<int>(p.certCount));

  logger::section("Result");
  Serial.print(F("  precheck: "));
  Serial.println(p.reason.c_str());
  Serial.println(F("  NOTE: this stage WRITES nothing (no SSL/certificate/clock change) and"));
  Serial.println(F("  sends NO HTTPS request. A 715 from a real GET is classified as a TLS"));
  Serial.println(F("  HANDSHAKE FAILURE (A76XX <errcode> 715 = \"Handshake failed\")."));
  if (p.desynced) {
    logger::note("AT channel lost synchronisation: restart (power-cycle) the device.");
  }
}

// Reads ONE bounded line from the ESP32 USB console (Serial). This NEVER touches
// the modem UART and NEVER forwards console input to the modem. The line is
// capped at appcfg::TIME_FEED_MAX_LINE characters; returns false on timeout.
static bool readConsoleTimeLine(uint32_t timeoutMs, std::string& line) {
  line.clear();
  const uint32_t start = millis();
  while (static_cast<uint32_t>(millis() - start) < timeoutMs) {
    while (Serial.available() > 0) {
      const int raw = Serial.read();
      if (raw < 0) {
        break;
      }
      const char c = static_cast<char>(raw);
      if (c == '\r') {
        continue;
      }
      if (c == '\n') {
        return true;  // a complete line arrived (it may still be invalid)
      }
      if (line.size() < appcfg::TIME_FEED_MAX_LINE) {
        line += c;  // bounded: extra characters are dropped, never buffered
      }
    }
    delay(10);
  }
  return false;
}

// Obtains a trusted UTC epoch from the operator's laptop over the USB console
// (bounded). Returns false when no VALID "TIME:<epoch>" arrived. Coordinates and
// device identifiers are never involved, and no date is ever embedded.
static bool obtainConsoleUtc(uint32_t& outEpoch) {
  outEpoch = 0;
  for (uint8_t attempt = 0; attempt < appcfg::TIME_FEED_TRIES; ++attempt) {
    Serial.println();
    Serial.print(F("TIME_REQUEST -- send 'TIME:<epoch>' on THIS USB console (try "));
    Serial.print(static_cast<int>(attempt + 1));
    Serial.print(F("/"));
    Serial.print(static_cast<int>(appcfg::TIME_FEED_TRIES));
    Serial.println(F(")"));
    Serial.flush();  // make sure the request is out before we block

    std::string line;
    if (!readConsoleTimeLine(appcfg::TIME_FEED_WAIT_MS, line)) {
      Serial.println(F("  no console line within the bounded wait."));
      continue;
    }
    uint32_t epoch = 0;
    if (timefeed::parseMessage(line, epoch)) {
      outEpoch = epoch;
      Serial.print(F("  accepted TIME, epoch = "));
      Serial.println(static_cast<unsigned long>(epoch));
      return true;
    }
    // Never echo or execute the raw line; only report the rejection.
    Serial.println(F("  rejected a console line (expected exactly TIME:<epoch>)."));
  }
  return false;
}

static void printTlsSetup(const tlsctx::Result& r) {
  logger::section("TLS context 1 provisioning (certificate verification)");
  Serial.print(F("  AT handshake        : "));
  Serial.println(r.handshakeOk ? F("OK") : F("FAILED"));

  Serial.print(F("  modem clock (before): "));
  if (r.clockBefore.empty()) {
    Serial.println(F("unreadable"));
  } else {
    Serial.println(r.clockBefore.c_str());
  }
  Serial.print(F("  clock usable        : "));
  Serial.println(r.clockWasUsable ? F("yes") : F("no"));
  if (r.clockWritten) {
    Serial.print(F("  clock written (UTC) : "));
    Serial.println(r.clockWriteOk ? F("OK") : F("FAILED"));
    Serial.print(F("  modem clock (after) : "));
    if (r.clockAfter.empty()) {
      Serial.println(F("unreadable"));
    } else {
      Serial.println(r.clockAfter.c_str());
    }
  }
  Serial.print(F("  CA download         : "));
  if (r.caUploaded) {
    Serial.print(F("OK ("));
    Serial.print(static_cast<int>(r.caUploadLen));
    Serial.println(F(" bytes, new file, existing certs untouched)"));
  } else {
    Serial.println(r.caUploadStarted ? F("FAILED") : F("not attempted"));
  }
  Serial.print(F("  context 1 writes    : "));
  Serial.println(r.contextConfigured ? F("OK") : F("failed / not reached"));
  Serial.print(F("  context 1 verified  : "));
  Serial.println(r.contextVerified ? F("yes") : F("no"));
  Serial.print(F("  TLS version / SNI   : "));
  Serial.print(r.sslversion);
  Serial.print(F(" / "));
  Serial.println(r.enableSni == 1 ? F("on") : F("off"));
  Serial.print(F("  authmode            : "));
  Serial.println(r.authmode);
  Serial.print(F("  ignorelocaltime     : "));
  Serial.println(r.ignorelocaltime);
  Serial.print(F("  CA assigned         : "));
  if (r.caAssigned) {
    Serial.println(r.caFile.c_str());
  } else {
    Serial.println(F("(none)"));
  }
  Serial.print(F("  CA file listed      : "));
  Serial.print(r.caFileListed ? F("yes") : F("no"));
  Serial.print(F("  (certificates: "));
  Serial.print(static_cast<int>(r.certCount));
  Serial.println(F(")"));

  logger::section("Provisioning result");
  Serial.print(F("  "));
  Serial.println(r.reason.c_str());
  Serial.println(F("  NOTE: SNI being ON is NOT proof that the hostname was verified. The CA"));
  Serial.println(F("  chain (server-certificate verification) and the hostname check are two"));
  Serial.println(F("  SEPARATE statements and are reported separately."));
  if (r.desynced) {
    logger::note("AT channel lost synchronisation: restart (power-cycle) the device.");
  }
}

static void runHttpsDiagnostic() {
  logger::banner("MOTORCYCLE TRACKER - CERTIFIED HTTPS (TLS context 1: TLS1.2 + CA)");

  httpstest::Plan plan;
  plan.url = appcfg::HTTPS_TEST_URL;
  plan.sslCfgId = appcfg::HTTPS_TEST_SSLCFG_ID;  // bind the HTTP service to ctx 1
  plan.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  plan.urcTimeoutMs = appcfg::HTTPS_TEST_URC_TIMEOUT_MS;
  plan.retries = 1;

  atModem.begin();

  // 0) Read-only snapshot of the DEFAULT context (never written): explains the
  //    insecure defaults that produced the earlier 715.
  httpstest::TlsPrecheck pre;
  httpstest::runTlsPrecheck(atModem, plan, pre, httpsStage, nullptr);
  printTlsPrecheck(pre);
  if (pre.desynced) {
    logger::note("HTTPS test NOT started (channel desynchronised).");
    return;
  }

  // 1) Trusted UTC from the operator's laptop over the USB console (bounded).
  //    GNSS readiness is NOT required for this test; Wi-Fi/NTP is not used.
  uint32_t trustedUtc = 0;
  if (!obtainConsoleUtc(trustedUtc)) {
    logger::note("No valid TIME:<epoch> from the USB console within the bound;");
    logger::note("the HTTPS test is NOT started (no date is embedded).");
    return;
  }

  // 2) Provision TLS context 1 (CA + 5 writes + re-read verification).
  tlsctx::Plan tp;
  tp.contextId = appcfg::HTTPS_TEST_SSLCFG_ID;
  tp.caFileName = appcfg::HTTPS_TEST_CA_FILE_NAME;
  tp.caPem = tlsctx::kIsrgRootX2Pem;
  tp.caPemLen = tlsctx::kIsrgRootX2PemLen;
  tp.trustedEpochUtc = trustedUtc;
  tp.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  tp.promptTimeoutMs = appcfg::HTTPS_TEST_PROMPT_TIMEOUT_MS;
  tp.certDownTimeoutMs = appcfg::HTTPS_TEST_CCERTDOWN_TIMEOUT_MS;
  tp.retries = 1;

  tlsctx::Result tr;
  tlsctx::runProvision(atModem, tp, tr, httpsStage, nullptr);
  printTlsSetup(tr);

  // 3) Only when the context is verified AND a correct clock exists: send ONE
  //    bounded GET to the fixed HTTPS root, bound to context 1.
  if (tr.desynced || tr.needsTrustedTime || !tr.contextVerified) {
    logger::note("Certified HTTPS test NOT started: see the provisioning result above.");
    if (tr.needsTrustedTime) {
      logger::note("The modem clock could not be set/verified from the console UTC.");
    }
    return;
  }

  httpstest::Result result;
  httpstest::run(atModem, plan, result, httpsStage, nullptr);
  printHttpsResult(result);

  Serial.println();
  Serial.println(F("Certified HTTPS test finished. Runs once per boot; the loop does not loop."));
}
#endif  // DIAG_HTTPS_TEST

void setup() {
  Serial.begin(appcfg::CONSOLE_BAUD);
  delay(1500);  // let the USB-UART bridge and the serial monitor settle

  printEnvironment();

#if defined(DIAG_HTTPS_TEST) && DIAG_HTTPS_TEST
  runHttpsDiagnostic();
#else
  diag::Report report;
  diag::runAll(atModem, report);
  diag::printSummary(report);

  Serial.println();
  Serial.println(F("Diagnostics finished. This sketch runs once per boot and does not loop."));
  Serial.println(F("Next step: follow docs/device-test-checklist.md to record the results."));
#endif
}

void loop() {
  // Intentionally empty: the diagnostic runs once per boot.
  delay(1000);
}
