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
#include <Preferences.h>
#include <esp_system.h>

#include <cstdio>
#include <ctime>
#include <string>

#include "arduino_at_stream.h"
#include "at_client.h"
#include "config.h"
#include "diagnostics.h"
#include "health_credentials.h"
#include "https_test.h"
#include "probe_boot.h"
#include "userdata_probe.h"
#include "isrg_root_x1_pem.h"
#include "isrg_root_x2_pem.h"
#include "logger.h"
#include "event_log.h"
#include "net_recovery.h"
#include "parsers.h"
#include "position_report.h"
#include "run_state.h"
#include "sensor_test.h"
#include "time_feed.h"
#include "tls_context.h"
#include "tracker.h"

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
#if defined(DIAG_TRACK_LOOP) && DIAG_TRACK_LOOP
  Serial.println(F("  Scope      : CONTINUOUS tracking (GNSS UTC, no laptop; <=1 position/60 s)."));
  // WHICH quality policy THIS IMAGE uses (coordinate-free): a strict image can never
  // be mistaken for the experimental one.
  Serial.print(F("  Quality    : "));
  Serial.println(appcfg::TRACK_LOOP_ALLOW_FAIR_QUALITY
                     ? F("EXPERIMENTAL (GOOD+FAIR accepted; FAIR is experimental)")
                     : F("STRICT (GOOD only)"));
  Serial.print(F("  Fair bounds: HDOP <= "));
  Serial.print(appcfg::TRACK_LOOP_FAIR_MAX_HDOP, 1);
  Serial.print(F("  PDOP <= "));
  Serial.println(appcfg::TRACK_LOOP_FAIR_MAX_PDOP, 1);
#elif defined(DIAG_TRACK_TEST) && DIAG_TRACK_TEST
  Serial.println(F("  Scope      : ONE real position report to our server (uniqueId, no IMEI)."));
#elif defined(DIAG_HTTPS_TEST) && DIAG_HTTPS_TEST
  Serial.println(F("  Scope      : bounded HTTPS reachability test (no position/ID sent)."));
#elif defined(DIAG_USERDATA_PROBE) && DIAG_USERDATA_PROBE
  Serial.println(F("  Scope      : USERDATA persistence probe (synthetic headers; no tracking)."));
#else
  Serial.println(F("  Scope      : diagnostics only (no tracking / HTTP / relay)."));
#endif
  Serial.println(F("  Scope note : PASS/FAIL/SKIP/UNKNOWN -- an unanswered check is"));
  Serial.println(F("               reported as SKIP or UNKNOWN, never as a false PASS."));
}

#if (defined(DIAG_HTTPS_TEST) && DIAG_HTTPS_TEST) || \
    (defined(DIAG_TRACK_TEST) && DIAG_TRACK_TEST)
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
  Serial.print(F("  HTTP status/errcode : "));
  if (r.parsed) {
    Serial.print(r.status);
    if (r.status >= 700 && r.status <= 799) {
      Serial.println(F("  (A76XX SSL/HTTP module error -- NOT an HTTP status)"));
    } else {
      Serial.println();
    }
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
  Serial.println(F("  sends NO HTTPS request. The A76XX 7xx codes in +HTTPACTION are MODULE"));
  Serial.println(F("  errors, NOT HTTP statuses: 715 = TLS handshake failure, 710 = the SSL"));
  Serial.println(F("  session could not be started."));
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
  logger::section("TLS context provisioning (certificate verification)");
  Serial.print(F("  TLS context id      : "));
  Serial.println(r.contextId);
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
  Serial.print(F("  CA file             : "));
  if (r.caUploaded && r.caAlreadyPresent) {
    Serial.print(F("REUSED existing file ("));
    Serial.print(static_cast<int>(r.caUploadLen));
    Serial.println(F(" bytes, NOT re-downloaded)"));
  } else if (r.caUploaded) {
    Serial.print(F("downloaded new file ("));
    Serial.print(static_cast<int>(r.caUploadLen));
    Serial.println(F(" bytes, existing certs untouched)"));
  } else {
    Serial.println(r.caUploadStarted ? F("download FAILED") : F("not attempted"));
  }
  Serial.print(F("  context writes      : "));
  Serial.print(r.contextConfigured ? F("OK") : F("failed / not reached"));
  Serial.print(F("   (id "));
  Serial.print(r.contextId);
  Serial.println(F(")"));
  Serial.print(F("  context verified    : "));
  Serial.print(r.contextVerified ? F("yes") : F("no"));
  Serial.print(F("   (id "));
  Serial.print(r.contextId);
  Serial.println(F(")"));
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

// Provisions ONE TLS context with its own CA file (each context uses a NEW,
// SEPARATE file -- nothing is deleted/overwritten) and sends ONE bounded GET,
// then prints both the provisioning and the HTTPS result. The SAME verification
// rules apply to EVERY context: TLS1.2, authmode=1 (server CA), SNI=1,
// ignorelocaltime=0 -- verification is NEVER disabled. Returns the parsed
// +HTTPACTION status (or -1 when no usable status was produced).
static int provisionAndGet(int ctxId,
                           const char* caFileName,
                           const char* caPem,
                           size_t caPemLen,
                           const char* url,
                           uint32_t trustedUtc,
                           bool& contextVerified,
                           bool& desynced) {
  contextVerified = false;
  desynced = false;

  tlsctx::Plan tp;
  tp.contextId = ctxId;
  tp.caFileName = caFileName;
  tp.caPem = caPem;
  tp.caPemLen = caPemLen;
  tp.trustedEpochUtc = trustedUtc;
  tp.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  tp.promptTimeoutMs = appcfg::HTTPS_TEST_PROMPT_TIMEOUT_MS;
  tp.certDownTimeoutMs = appcfg::HTTPS_TEST_CCERTDOWN_TIMEOUT_MS;
  tp.retries = 1;

  tlsctx::Result tr;
  tlsctx::runProvision(atModem, tp, tr, httpsStage, nullptr);
  printTlsSetup(tr);
  contextVerified = tr.contextVerified;
  desynced = tr.desynced;

  if (tr.desynced || tr.needsTrustedTime || !tr.contextVerified) {
    logger::note("Certified HTTPS test NOT started for this context: see the result above.");
    if (tr.needsTrustedTime) {
      logger::note("The modem clock could not be set/verified from the console UTC.");
    }
    return -1;
  }

  httpstest::Plan hp;
  hp.url = url;
  hp.sslCfgId = ctxId;  // bind the HTTP service to THIS context
  hp.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  hp.urcTimeoutMs = appcfg::HTTPS_TEST_URC_TIMEOUT_MS;
  hp.retries = 1;

  httpstest::Result r;
  httpstest::run(atModem, hp, r, httpsStage, nullptr);
  printHttpsResult(r);
  desynced = desynced || r.desynced;
  return r.parsed ? r.status : -1;
}

// One, URL-free status line for the comparison summary.
static void printTargetStatusLine(int status, bool contextVerified) {
  if (!contextVerified) {
    Serial.println(F("[not attempted] the TLS context was not verified"));
  } else if (status >= 100 && status <= 599) {
    Serial.print(F("[PASS] HTTP "));
    Serial.println(status);
  } else if (status >= 0) {
    Serial.print(F("[FAIL] A76XX SSL/HTTP code "));
    Serial.println(status);
  } else {
    Serial.println(F("[UNKNOWN] no usable status came back"));
  }
}

static void runHttpsDiagnostic() {
  logger::banner("MOTORCYCLE TRACKER - CERTIFIED HTTPS COMPARISON (ECDSA ctx1 vs RSA ctx2)");

  httpstest::Plan plan;  // used ONLY by the read-only precheck below
  plan.url = appcfg::HTTPS_TEST_URL;
  plan.sslCfgId = appcfg::HTTPS_TEST_SSLCFG_ID;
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
    logger::note("HTTPS comparison NOT started (channel desynchronised).");
    return;
  }

  // 1) ONE trusted UTC from the operator's laptop over the USB console (bounded).
  //    The SAME clock is used for BOTH targets; GNSS readiness is NOT required
  //    and Wi-Fi/NTP is not used. No date is embedded.
  uint32_t trustedUtc = 0;
  if (!obtainConsoleUtc(trustedUtc)) {
    logger::note("No valid TIME:<epoch> from the USB console within the bound;");
    logger::note("the HTTPS comparison is NOT started (no date is embedded).");
    return;
  }

  // 2) ECDSA target (TLS context 1 + ISRG Root X2).
  bool ecdsaCtxOk = false;
  bool ecdsaDesync = false;
  const int ecdsaStatus = provisionAndGet(
      appcfg::HTTPS_TEST_SSLCFG_ID, appcfg::HTTPS_TEST_CA_FILE_NAME,
      tlsctx::kIsrgRootX2Pem, tlsctx::kIsrgRootX2PemLen, appcfg::HTTPS_TEST_URL,
      trustedUtc, ecdsaCtxOk, ecdsaDesync);
  if (ecdsaDesync) {
    logger::note("Channel desynchronised: the RSA comparison target is NOT attempted.");
    return;
  }

  // 3) RSA target (TLS context 2 + ISRG Root X1), ONLY while the channel is in sync.
  bool rsaCtxOk = false;
  bool rsaDesync = false;
  const int rsaStatus = provisionAndGet(
      appcfg::HTTPS_RSA_SSLCFG_ID, appcfg::HTTPS_RSA_CA_FILE_NAME,
      tlsctx::kIsrgRootX1Pem, tlsctx::kIsrgRootX1PemLen, appcfg::HTTPS_TEST_RSA_URL,
      trustedUtc, rsaCtxOk, rsaDesync);

  // 4) Comparison -- reported as a DIFFERENCE between two controlled targets,
  //    NEVER as proof about ECDSA support.
  logger::section("CONTROLLED COMPARISON (same rules; two different targets)");
  Serial.println(F("  Both: TLS1.2, authmode=1 (server CA), SNI=1, ignorelocaltime=0, ONE GET."));
  Serial.print(F("  ECDSA target (ctx 1, ISRG Root X2): "));
  printTargetStatusLine(ecdsaStatus, ecdsaCtxOk);
  Serial.print(F("  RSA   target (ctx 2, ISRG Root X1): "));
  printTargetStatusLine(rsaStatus, rsaCtxOk);
  Serial.println(F("  NOTE: an RSA success is NOT proof that ECDSA is unsupported. This records"));
  Serial.println(F("  only whether the two controlled targets behave differently on this modem"));
  Serial.println(F("  build. Certificate verification was NOT disabled for either target."));
  if (rsaDesync) {
    logger::note("AT channel lost synchronisation: restart (power-cycle) the device.");
  }

  Serial.println();
  Serial.println(F("Certified HTTPS comparison finished. Runs once per boot; the loop does not loop."));
}
#endif  // DIAG_HTTPS_TEST || DIAG_TRACK_TEST

#if defined(DIAG_USERDATA_PROBE) && DIAG_USERDATA_PROBE
// ---------------------------------------------------------------------------
// DIAGNOSTIC-ONLY USERDATA persistence probe (SEPARATE image).
//
// It never runs the tracker, never sends a position and never enables the
// experimental authorized path of the normal transport. It sends synthetic
// X-Moto-Probe headers only, and it REFUSES to transmit anything when no probe
// endpoint is configured (the endpoint/raw-header capture is unverified).
// AT+HTTPTERM being accepted is NOT evidence that USERDATA was cleared: only the
// server-side raw-header records can decide that.
// ---------------------------------------------------------------------------
static void probeStage(void* /*ctx*/, const char* stageName) {
  Serial.print(F("  [stage] "));
  Serial.println(stageName);
}

static void printProbeExchange(const char* label,
                               const userdataprobe::Exchange& e) {
  Serial.print(F("    "));
  Serial.print(label);
  Serial.print(F(": url="));
  Serial.print(e.urlSet ? F("set") : F("not set"));
  Serial.print(F("  header="));
  Serial.print(e.headerSet ? F("set") : F("none/failed"));
  Serial.print(F("  HTTP="));
  if (!e.actionAccepted) {
    Serial.println(F("action not accepted"));
  } else if (!e.parsed) {
    Serial.println(F("no usable +HTTPACTION"));
  } else {
    Serial.println(e.status);
  }
}

static void runUserdataProbe() {
  userdataprobe::Plan plan;
  plan.baseUrl = appcfg::USERDATA_PROBE_URL;
  plan.allowedHost = appcfg::USERDATA_PROBE_HOST;
  plan.sslCfgId = appcfg::TRACK_SSLCFG_ID;
  plan.runId = appcfg::USERDATA_PROBE_RUN_ID;
  plan.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  plan.urcTimeoutMs = appcfg::HTTPS_TEST_URC_TIMEOUT_MS;

  if (!userdataprobe::configured(plan)) {
    logger::section("USERDATA probe NOT CONFIGURED");
    logger::note("No probe endpoint is configured/verified. The server endpoint and");
    logger::note("its RAW-HEADER capture are NOT verified in this firmware, so no");
    logger::note("target is shipped and NO AT/HTTP request is sent (the modem UART");
    logger::note("is not opened at all).");
    logger::note("Fill USERDATA_PROBE_URL/HOST/RUN_ID only after server verification.");
    return;
  }

  // PREPARATION FIRST (fail-closed): trusted GNSS UTC -> verified TLS context 2
  // (clock set from that UTC, existing CA reused, TLS1.2/authmode=1/SNI=1/
  // ignorelocaltime=0 re-read and confirmed) -> attached + active PDP. ONLY when
  // every precondition holds may the R0..R3 sequence touch USERDATA/HTTPACTION.
  probeboot::Plan bp;
  bp.probe = plan;
  // EXPLICIT sequence choice (never implicit): see appcfg::USERDATA_PROBE_BASELINE_ONLY.
  bp.probe.sequence = appcfg::USERDATA_PROBE_BASELINE_ONLY
                          ? userdataprobe::Sequence::BaselineOnly
                          : userdataprobe::Sequence::Full;
  bp.budgetMs = appcfg::USERDATA_PROBE_BUDGET_MS;
  bp.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;

  bp.gnss.maxWaitMs = appcfg::TRACK_GNSS_MAX_WAIT_MS;
  bp.gnss.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  bp.gnss.powerTimeoutMs = appcfg::AT_TIMEOUT_POWER_MS;
  bp.gnss.readyWaitMs = appcfg::GNSS_READY_WAIT_MS;
  bp.gnss.offConfirmWaitMs = appcfg::GNSS_POWEROFF_CONFIRM_MS;
  bp.gnss.probeTimeoutMs = appcfg::GNSS_READY_PROBE_TIMEOUT_MS;
  bp.gnss.maxProbeRounds = appcfg::GNSS_READY_MAX_PROBES;
  bp.gnss.maxOffConfirmAttempts = appcfg::GNSS_POWEROFF_MAX_TRIES;
  bp.gnss.allowRecovery = appcfg::GNSS_RECOVERY_ALLOWED;
  bp.gnss.retries = 1;
  bp.gnss.captureFix = false;  // UTC only: the probe needs no position

  bp.tls.contextId = appcfg::TRACK_SSLCFG_ID;
  bp.tls.caFileName = appcfg::TRACK_CA_FILE_NAME;
  bp.tls.caPem = tlsctx::kIsrgRootX1Pem;
  bp.tls.caPemLen = tlsctx::kIsrgRootX1PemLen;
  bp.tls.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  bp.tls.promptTimeoutMs = appcfg::HTTPS_TEST_PROMPT_TIMEOUT_MS;
  bp.tls.certDownTimeoutMs = appcfg::HTTPS_TEST_CCERTDOWN_TIMEOUT_MS;
  bp.tls.retries = 1;

  atModem.begin();
  probeboot::Result br;
  probeboot::run(atModem, nowMs, delayMs, bp, br, probeStage, nullptr);

  logger::section("USERDATA probe BOOT PREPARATION (fail-closed)");
  Serial.print(F("  sequence (R0-only vs full R0-R3) : "));
  Serial.println(br.probeRan ? (appcfg::USERDATA_PROBE_BASELINE_ONLY
                                   ? F("BaselineOnly (headerless R0)")
                                   : F("Full R0->R1->R2->R3"))
                             : F("not started"));
  Serial.print(F("  AT handshake / trusted GNSS UTC : "));
  Serial.print(br.handshakeOk ? F("OK") : F("FAILED"));
  Serial.print(F(" / "));
  Serial.println(br.gnssOk ? F("OK") : F("NOT available"));
  Serial.print(F("  clock verified / CA             : "));
  Serial.print(br.clockOk ? F("OK") : F("NOT verified"));
  Serial.print(F(" / "));
  Serial.print(br.caOk ? F("OK") : F("NOT ready"));
  Serial.println(br.caReused ? F("  (existing CA reused)") : F("  (CA written)"));
  Serial.print(F("  TLS context / PDP               : "));
  Serial.print(br.contextOk ? F("verified") : F("NOT verified"));
  Serial.print(F(" / "));
  Serial.println(br.pdpOk ? F("attached+active") : F("NOT ready"));
  Serial.print(F("  preparation stop reason         : "));
  Serial.println(br.reason.empty() ? "none" : br.reason.c_str());
  if (br.state != probeboot::Result::State::ProbeRan) {
    logger::note("STOPPED BEFORE ANY USERDATA/HTTPACTION: a precondition is missing.");
    Serial.println();
    return;
  }
  const userdataprobe::Result& r = br.probe;

  logger::section("USERDATA probe result (synthetic headers only)");
  Serial.print(F("  AT handshake / preconditions : "));
  Serial.print(r.handshakeOk ? F("OK") : F("FAILED"));
  Serial.print(F(" / "));
  Serial.println(r.preconditionsOk ? F("OK") : F("not verified"));
  printProbeExchange("R0 baseline (no USERDATA)", r.baseline);
  printProbeExchange("R1 apply synthetic A", r.appliedA);
  printProbeExchange("R2 overwrite with B", r.overwrittenB);
  printProbeExchange("R3 after HTTPTERM (no USERDATA)", r.afterTerm);
  Serial.print(F("  HTTPTERM / re-init          : "));
  Serial.print(r.firstTermOk ? F("OK") : F("not confirmed"));
  Serial.print(F(" / "));
  Serial.println(r.secondInitOk ? F("OK") : F("not reached"));
  Serial.print(F("  completed                   : "));
  Serial.println(r.completed ? F("yes") : F("no"));
  Serial.print(F("  channel desynchronised      : "));
  Serial.println(r.desynced ? F("yes (restart required)") : F("no"));
  Serial.print(F("  reason                      : "));
  Serial.println(r.reason.c_str());
  logger::note("INTERPRETATION IS SERVER-SIDE: only raw-header records decide retention,");
  logger::note("overwrite and post-HTTPTERM behaviour. An HTTPTERM OK is NOT cleanup proof.");
  logger::note("A USERDATA header may also survive from an earlier boot; R0 shows that.");
  Serial.println();
  Serial.println(F("USERDATA probe finished. Runs once per boot; the loop does not loop."));
}
#endif  // DIAG_USERDATA_PROBE

#if defined(DIAG_TRACK_TEST) && DIAG_TRACK_TEST
// Prints the GNSS result WITHOUT any coordinate: fix yes/no, the UTC time and how
// long the bounded search took. Latitude/longitude are intentionally NOT printed.
static void printGnssResult(const gnsstime::Result& g) {
  logger::section("GNSS fix (bounded; coordinates NOT printed)");
  Serial.print(F("  AT handshake      : "));
  Serial.println(g.handshakeOk ? F("OK") : F("FAILED"));
  Serial.print(F("  GNSS engine ready : "));
  Serial.println(g.engineReady ? F("yes") : F("no / not confirmed"));
  Serial.print(F("  valid fix         : "));
  Serial.println(g.fix.valid ? F("YES") : F("no"));
  Serial.print(F("  fix UTC date      : "));
  if (g.utcDate.empty()) {
    Serial.println(F("n/a"));
  } else {
    Serial.println(g.utcDate.c_str());
  }
  Serial.print(F("  fix UTC time      : "));
  if (g.utcTime.empty()) {
    Serial.println(F("n/a"));
  } else {
    Serial.println(g.utcTime.c_str());
  }
  Serial.print(F("  fix epoch (s)     : "));
  Serial.println(static_cast<unsigned long>(g.epochUtc));
  Serial.print(F("  search waited (ms): "));
  Serial.println(static_cast<unsigned long>(g.waitedMs));
  Serial.println(F("  NOTE: latitude/longitude are NOT printed by this firmware."));
  if (g.desynced) {
    logger::note("AT channel lost synchronisation: restart (power-cycle) the device.");
  }
}

// Prints ONLY the send result: reachability, whether a request was sent and the
// status. The coordinate URL is NEVER printed.
static void printPositionResult(const posreport::Result& p) {
  logger::section("Position report result (URL and coordinates NOT printed)");
  Serial.print(F("  server root HTTP  : "));
  if (p.rootStatus >= 0) {
    Serial.println(p.rootStatus);
  } else {
    Serial.println(F("n/a"));
  }
  Serial.print(F("  root reachable    : "));
  Serial.println(p.reachable ? F("yes (HTTP 200)") : F("no"));
  Serial.print(F("  ingest URL built  : "));
  Serial.println(p.urlBuilt ? F("yes") : F("no"));
  Serial.print(F("  position sent     : "));
  Serial.println(p.sent ? F("yes") : F("no"));
  Serial.print(F("  ingest HTTP status: "));
  if (p.parsed) {
    Serial.println(p.status);
  } else {
    Serial.println(F("n/a"));
  }
  logger::section("Result");
  Serial.print(F("  "));
  Serial.println(p.reason.c_str());
  Serial.println(F("  NOTE: an HTTP 200 means the server ACCEPTED the request. It is NOT"));
  Serial.println(F("  proof that the point appears on a map; the map/server record is"));
  Serial.println(F("  verified SEPARATELY."));
  if (p.desynced) {
    logger::note("AT channel lost synchronisation: restart (power-cycle) the device.");
  }
}

static void runTrackTest() {
  logger::banner("MOTORCYCLE TRACKER - FIRST REAL POSITION TO TRACCAR (RSA ctx 2)");

  atModem.begin();

  // 1) ONE trusted UTC from the laptop over the USB console (bounded). No date is
  //    embedded; GNSS/NTP/Wi-Fi are not used for the clock.
  uint32_t trustedUtc = 0;
  if (!obtainConsoleUtc(trustedUtc)) {
    logger::note("No valid TIME:<epoch> from the USB console within the bound;");
    logger::note("the position report is NOT started (no date is embedded).");
    return;
  }

  // 2) Provision TLS context 2 with the ISRG Root X1 CA (SAME verified rules:
  //    TLS1.2, authmode=1, SNI=1, ignorelocaltime=0).
  tlsctx::Plan tp;
  tp.contextId = appcfg::TRACK_SSLCFG_ID;
  tp.caFileName = appcfg::TRACK_CA_FILE_NAME;
  tp.caPem = tlsctx::kIsrgRootX1Pem;
  tp.caPemLen = tlsctx::kIsrgRootX1PemLen;
  tp.trustedEpochUtc = trustedUtc;
  tp.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  tp.promptTimeoutMs = appcfg::HTTPS_TEST_PROMPT_TIMEOUT_MS;
  tp.certDownTimeoutMs = appcfg::HTTPS_TEST_CCERTDOWN_TIMEOUT_MS;
  tp.retries = 1;

  tlsctx::Result tr;
  tlsctx::runProvision(atModem, tp, tr, httpsStage, nullptr);
  printTlsSetup(tr);
  if (tr.desynced || tr.needsTrustedTime || !tr.contextVerified) {
    logger::note("Position report NOT started: TLS context 2 was not provisioned.");
    return;
  }

  // 3) GNSS: drive the EXISTING verified readiness flow and wait for a FRESH,
  //    validated fix. The whole search is capped at TRACK_GNSS_MAX_WAIT_MS (<=10 min).
  gnsstime::Plan gp;
  gp.maxWaitMs = appcfg::TRACK_GNSS_MAX_WAIT_MS;
  gp.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  gp.powerTimeoutMs = appcfg::AT_TIMEOUT_POWER_MS;
  gp.readyWaitMs = appcfg::GNSS_READY_WAIT_MS;
  gp.offConfirmWaitMs = appcfg::GNSS_POWEROFF_CONFIRM_MS;
  gp.probeTimeoutMs = appcfg::GNSS_READY_PROBE_TIMEOUT_MS;
  gp.maxProbeRounds = appcfg::GNSS_READY_MAX_PROBES;
  gp.maxOffConfirmAttempts = appcfg::GNSS_POWEROFF_MAX_TRIES;
  gp.allowRecovery = appcfg::GNSS_RECOVERY_ALLOWED;
  gp.retries = 1;
  gp.captureFix = true;  // opt in: THIS test needs the actual coordinates

  gnsstime::Result gr;
  gnsstime::run(atModem, nowMs, delayMs, gp, gr, httpsStage, nullptr);
  printGnssResult(gr);
  if (gr.desynced) {
    logger::note("Position report NOT started (AT channel lost synchronisation).");
    return;
  }
  if (!gr.timeFound || !gr.fix.valid) {
    logger::note("No valid GNSS fix within the bounded window; NOTHING was sent.");
    return;
  }

  // 4) Send exactly ONE position over the verified TLS context 2. A web-root
  //    HTTP 200 is required first; HTTPTERM runs on every non-desync exit.
  posreport::Options po;
  po.rootUrl = appcfg::TRACK_SERVER_ROOT_URL;
  po.baseUrl = appcfg::TRACK_INGEST_URL;
  po.uniqueId = appcfg::TRACK_UNIQUE_ID;
  po.sslCfgId = appcfg::TRACK_SSLCFG_ID;
  po.nowEpochUtc = trustedUtc;  // freshness reference (from the USB UTC feed)
  po.maxFixAgeSec = appcfg::TRACK_MAX_FIX_AGE_SEC;
  po.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  po.urcTimeoutMs = appcfg::HTTPS_TEST_URC_TIMEOUT_MS;
  po.retries = 1;

  posreport::Result pr;
  posreport::run(atModem, po, gr.fix, gr.epochUtc, pr, httpsStage, nullptr);
  printPositionResult(pr);

  Serial.println();
  Serial.println(F("First-position test finished. Runs ONCE per boot; the loop does not loop."));
}
#endif  // DIAG_TRACK_TEST

#if defined(DIAG_TRACK_LOOP) && DIAG_TRACK_LOOP
// --- Continuous, computer-independent tracker (opt-in track-loop env) --------
// CPU-free status view: no coordinate URL, no raw GNSS answer, no IMEI, no
// secret is ever printed. Hostname verification is NEVER declared proven here.

// ---------------------------------------------------------------------------
// PERSISTENT RUN STATE (see run_state.h)
//
// The device has NO flash log, so a silent outage could never be explained after
// a power cut. This record fixes exactly that -- but ONLY for SIGNIFICANT
// TRANSITIONS (boot, first quality fix, accepted send, error-class change,
// bounded-recovery outcome, queue hygiene), and never more often than
// runstate::kDefaultMinWriteGapMs: writing on every poll or stage would wear the
// flash AND distort the very timing it is meant to explain.
//
// The record is coordinate-free: no URL, no IMEI, no APN value, no secret.
// ---------------------------------------------------------------------------
static Preferences g_prefs;
static bool g_prefsOk = false;
static runstate::Record g_record;
static uint32_t g_lastStateWriteMs = 0;        // 0 = nothing written this boot
static const tracker::Status* g_status = nullptr;  // live state while run() runs

// ---------------------------------------------------------------------------
// PERSISTENT EVENT LOG (see event_log.h).
//
// Fixed-capacity ring in the EXISTING NVS partition (namespace "evlog", keys
// "e0".."eN"): no partition change, no flash erase. The store below is the ONLY
// device-side part; the ring/coalescing/integrity logic is host-tested.
// ---------------------------------------------------------------------------
class NvsEventStore : public eventlog::Store {
 public:
  bool begin() {
    ok_ = prefs_.begin("evlog", /*readOnly=*/false);
    return ok_;
  }
  uint16_t capacity() const override { return eventlog::kCapacity; }
  eventlog::ReadResult read(uint16_t slot, std::string& out) override {
    if (!ok_) {
      return eventlog::ReadResult::Error;
    }
    char key[12];
    std::snprintf(key, sizeof(key), "e%u", static_cast<unsigned>(slot));
    if (!prefs_.isKey(key)) {
      return eventlog::ReadResult::Empty;
    }
    // The value is stored as a STRING, so its length MUST come from getString().
    // DEVICE-ONLY TRAP: Preferences::getBytesLength() is a BLOB-only call -- on a
    // string key it returns 0, which would make every slot look EMPTY (a bug the
    // host tests cannot observe, because they use a fake store).
    const String v = prefs_.getString(key, String());
    if (v.length() == 0) {
      return eventlog::ReadResult::Empty;
    }
    if (v.length() > 512) {  // a bounded read: never trust an oversized value
      return eventlog::ReadResult::Error;
    }
    out.assign(v.c_str(), v.length());
    return eventlog::ReadResult::Ok;
  }
  bool write(uint16_t slot, const std::string& data) override {
    if (!ok_) {
      return false;
    }
    char key[12];
    std::snprintf(key, sizeof(key), "e%u", static_cast<unsigned>(slot));
    return prefs_.putString(key, data.c_str()) > 0;
  }

 private:
  Preferences prefs_;
  bool ok_ = false;
};

static NvsEventStore g_nvsEvents;
static eventlog::Log g_eventLog;
static bool g_evOk = false;
static uint32_t evNowMs() { return static_cast<uint32_t>(millis()); }
static uint32_t evNowUs() { return static_cast<uint32_t>(micros()); }

// Reads and prints the persistent event log. It NEVER erases, NEVER changes a
// modem setting and NEVER needs the tracking loop to finish. `includeCurrent`
// false prints ONLY the previous session.
static void printEventLog(bool includeCurrent) {
  if (!g_evOk) {
    Serial.println(F("  [log] NVS unavailable; no event log is persisted"));
    return;
  }
  std::vector<eventlog::RecordView> recs;
  g_eventLog.readAll(recs);
  const eventlog::Stats& st = g_eventLog.stats();
  Serial.println(F("  -- persistent EVENT LOG (oldest first; coordinate-free) --"));
  Serial.print(F("  log stats: writes="));
  Serial.print(static_cast<unsigned long>(st.writes));
  Serial.print(F(" writeErrors="));
  Serial.print(static_cast<unsigned long>(st.writeErrors));
  Serial.print(F(" readErrors="));
  Serial.print(static_cast<unsigned long>(st.readErrors));
  Serial.print(F(" corrupt="));
  Serial.print(static_cast<unsigned long>(st.corruptSkipped));
  Serial.print(F(" coalesced="));
  Serial.print(static_cast<unsigned long>(st.coalesced));
  Serial.print(F(" summaries="));
  Serial.print(static_cast<unsigned long>(st.summariesFlushed));
  Serial.print(F(" overwritten="));
  Serial.print(static_cast<unsigned long>(st.overwritten));
  Serial.print(F(" evictions="));
  Serial.println(static_cast<unsigned long>(st.pendingEvictions));
  Serial.print(F("  write us last/max: "));
  Serial.print(static_cast<unsigned long>(st.lastWriteUs));
  Serial.print(F(" / "));
  Serial.print(static_cast<unsigned long>(st.maxWriteUs));
  Serial.print(F("   capacity="));
  Serial.print(static_cast<unsigned>(eventlog::kCapacity));
  Serial.print(F("   records="));
  Serial.println(static_cast<unsigned>(g_eventLog.count()));
  if (recs.empty()) {
    Serial.println(F("  (empty)"));
    return;
  }
  for (const eventlog::RecordView& r : recs) {
    if (!includeCurrent && r.boot == g_record.bootCount) {
      continue;
    }
    // ONE shared formatter (eventlog::formatRecord) is used by the console dump
    // AND by exportLines(), so a diagnostic field written to flash can NEVER be
    // lost in the dump. Old (v1) records format identically.
    Serial.print(F("  "));
    Serial.println(eventlog::formatRecord(r, g_record.bootCount).c_str());
  }
}

// The ONLY console command this firmware accepts while running: LOG_DUMP (the
// whole ring) or LOG_PREV (the previous session). Any other console input is
// IGNORED: it is NEVER executed and NEVER forwarded to the modem UART.
static void handleLogConsoleLine(const std::string& line) {
  if (line == "LOG_DUMP") {
    printEventLog(/*includeCurrent=*/true);
  } else if (line == "LOG_PREV") {
    printEventLog(/*includeCurrent=*/false);
  }
}

static void pollLogConsole() {
  static std::string line;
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
      handleLogConsoleLine(line);
      line.clear();
    } else if (line.size() < appcfg::TIME_FEED_MAX_LINE) {
      line += c;  // bounded: extra characters are dropped
    }
  }
}

// Compile-time build stamp: a SHORT identity for the RUNNING image. Offline there
// is no git hash to read at runtime, so the compiler-provided date/time is used
// and printed AS-IS (never presented as a source revision).
static const char* kBuildStamp = __DATE__ " " __TIME__;

static const char* resetReasonText(int reason) {
  switch (reason) {
    case ESP_RST_POWERON:
      return "power-on / battery connect";
    case ESP_RST_EXT:
      return "external pin reset";
    case ESP_RST_SW:
      return "software restart (esp_restart)";
    case ESP_RST_PANIC:
      return "PANIC (exception / abort) -- see the panic log lines";
    case ESP_RST_INT_WDT:
      return "interrupt watchdog";
    case ESP_RST_TASK_WDT:
      return "TASK watchdog";
    case ESP_RST_WDT:
      return "other watchdog";
    case ESP_RST_DEEPSLEEP:
      return "deep-sleep wake";
    case ESP_RST_BROWNOUT:
      return "BROWNOUT (supply dropped)";
    case ESP_RST_SDIO:
      return "SDIO reset";
    default:
      return "unknown";
  }
}

static void refreshRecordFromStatus() {
  if (g_status == nullptr) {
    return;
  }
  if (g_status->lastGnssEpoch != 0) {
    g_record.lastGnssEpoch = g_status->lastGnssEpoch;
  }
  if (g_status->lastHttpEpoch != 0) {
    g_record.lastHttpEpoch = g_status->lastHttpEpoch;
    g_record.lastHttpStatus = g_status->lastHttpStatus;
  }
  runstate::ErrorClass cls = runstate::ErrorClass::None;
  if (g_status->lastErrorClass.empty()) {
    g_record.lastError = runstate::ErrorClass::None;
  } else if (runstate::errorClassFromText(g_status->lastErrorClass, cls)) {
    g_record.lastError = cls;
  }
}

static void persistRunState(const char* why) {
  if (!g_prefsOk) {
    return;
  }
  const uint32_t nowMs = static_cast<uint32_t>(millis());
  if (!runstate::shouldWrite(nowMs, g_lastStateWriteMs, true,
                            runstate::kDefaultMinWriteGapMs)) {
    return;  // bounded write rate: a transition is never written more often
  }
  refreshRecordFromStatus();
  const std::string encoded = runstate::encode(g_record);
  const size_t written = g_prefs.putString("state", encoded.c_str());
  if (written == 0) {
    Serial.println(F("  [state] persistent write FAILED (record unchanged)"));
    return;
  }
  g_lastStateWriteMs = nowMs;
  Serial.print(F("  [state] persisted ("));
  Serial.print(why);
  Serial.print(F("): "));
  Serial.println(encoded.c_str());
}

// PERIODIC STATUS printer (coordinate-free): the ACTIVE policy, the MEASURED stack
// headroom and the quality/route counters, so a RUNNING device stays observable
// without waiting for the loop to stop.
static void printPeriodicStatus() {
  if (g_status == nullptr) {
    return;
  }
  const tracker::Status& st = *g_status;
  Serial.print(F("  [status] policy="));
  Serial.print(appcfg::TRACK_LOOP_ALLOW_FAIR_QUALITY ? F("EXPERIMENTAL")
                                                     : F("STRICT"));
  Serial.print(F(" stackFree="));
  Serial.print(static_cast<unsigned long>(uxTaskGetStackHighWaterMark(nullptr)));
  Serial.print(F(" good="));
  Serial.print(static_cast<unsigned long>(st.goodSamples));
  Serial.print(F(" fair="));
  Serial.print(static_cast<unsigned long>(st.fairSamples));
  Serial.print(F(" rejected="));
  Serial.print(static_cast<unsigned long>(st.rejectedSamples));
  Serial.print(F(" queue="));
  Serial.print(static_cast<unsigned>(st.queue.count));
  Serial.print(F(" attempts="));
  Serial.print(static_cast<unsigned long>(st.attemptCount));
  Serial.print(F(" sent="));
  Serial.print(static_cast<unsigned long>(st.successCount));
  Serial.print(F(" sendIntervalSec="));
  Serial.print(static_cast<unsigned>(st.lastEffectiveSendIntervalSec));
  Serial.print(F(" anchor="));
  Serial.print(st.anchor.hasAnchor ? F("yes") : F("no"));
  Serial.print(F(" moving="));
  Serial.print(st.movement.moving ? F("yes") : F("no"));
  Serial.print(F(" health="));
  Serial.println(st.healthClass.c_str());
}

static void trackStage(void* /*ctx*/, const char* stage) {
  Serial.print(F("  [stage] "));
  Serial.println(stage);
  // TRANSITIONS ONLY: a stage line is NOT a persistent event.
  const std::string s(stage);
  if (s == "periodic status") {
    printPeriodicStatus();
    return;
  }
  if (s.find("quality sample") != std::string::npos) {
    persistRunState("first quality fix / anchor feed");
  } else if (s.find("send result: HTTP 200") != std::string::npos) {
    persistRunState("accepted send");
  } else if (s.find("AT channel re-verified after a desync") != std::string::npos) {
    persistRunState("desync recovered");
  } else if (s.find("could not be re-verified") != std::string::npos) {
    persistRunState("desync recovery failed (blocker reported)");
  } else if (s.find("queue hygiene") != std::string::npos) {
    persistRunState("stale queued records refused");
  } else if (s.find("network NOT ready") != std::string::npos) {
    persistRunState("network class failure");
  } else if (s.find("data link ready") != std::string::npos) {
    persistRunState("data link recovered/verified");
  }
}

static void printTrackStatus(const tracker::Status& st, tracker::Step last) {
  logger::section("Continuous tracker status (URL / coordinates NOT printed)");
  Serial.print(F("  last step         : "));
  Serial.println(tracker::stepText(last));
  Serial.print(F("  AT handshake      : "));
  Serial.println(st.handshakeOk ? F("OK") : F("not yet"));
  Serial.print(F("  TLS context 2     : "));
  Serial.println(st.contextVerified
                     ? F("provisioned + verified (ISRG Root X1)")
                     : F("not verified"));
  Serial.print(F("  modem clock ready : "));
  Serial.println(st.clockReady ? F("yes") : F("no"));
  Serial.print(F("  startup root check: "));
  if (!st.rootChecked) {
    Serial.println(F("not run"));
  } else {
    Serial.print(st.rootOk ? F("HTTP 200") : F("not HTTP 200"));
    Serial.print(F(" (status "));
    Serial.print(st.lastRootStatus);
    Serial.println(F(")"));
  }
  Serial.print(F("  reference UTC (s) : "));
  if (!st.haveReference) {
    Serial.println(F("none yet"));
  } else {
    const uint32_t nowEpoch = trackpolicy::projectEpoch(
        st.refEpoch, st.refMs, static_cast<uint32_t>(millis()));
    Serial.print(static_cast<unsigned long>(st.refEpoch));
    Serial.print(F("  (projected now "));
    Serial.print(static_cast<unsigned long>(nowEpoch));
    Serial.println(F(")"));
  }
  Serial.print(F("  last fix age (s)  : "));
  if (!st.haveReference || st.lastFixEpoch == 0) {
    Serial.println(F("n/a"));
  } else {
    const uint32_t nowEpoch = trackpolicy::projectEpoch(
        st.refEpoch, st.refMs, static_cast<uint32_t>(millis()));
    Serial.println(static_cast<unsigned long>(
        nowEpoch >= st.lastFixEpoch ? nowEpoch - st.lastFixEpoch : 0));
  }
  Serial.print(F("  last HTTP status  : "));
  Serial.println(st.lastHttpStatus);
  Serial.print(F("  send attempts     : "));
  Serial.println(static_cast<unsigned long>(st.attemptCount));
  Serial.print(F("  successful sends  : "));
  Serial.println(static_cast<unsigned long>(st.successCount));
  Serial.print(F("  skipped cycles    : "));
  Serial.println(static_cast<unsigned long>(st.skipCount));

  Serial.println(F("  -- last GNSS acquisition (coordinate-free) --"));
  Serial.print(F("  polls / no-fix    : "));
  Serial.print(static_cast<unsigned long>(st.gnssPolls));
  Serial.print(F(" / "));
  Serial.println(static_cast<unsigned long>(st.gnssNoFix));
  Serial.print(F("  malformed/missing : "));
  Serial.print(static_cast<unsigned long>(st.gnssMalformed));
  Serial.print(F(" / "));
  Serial.println(static_cast<unsigned long>(st.gnssMissing));
  Serial.print(F("  timeout / error   : "));
  Serial.print(static_cast<unsigned long>(st.gnssTimeouts));
  Serial.print(F(" / "));
  Serial.println(static_cast<unsigned long>(st.gnssErrors));
  Serial.print(F("  overflow / busy   : "));
  Serial.print(static_cast<unsigned long>(st.gnssOverflows));
  Serial.print(F(" / "));
  Serial.println(static_cast<unsigned long>(st.gnssBusy));
  Serial.print(F("  invalid-utc fixes : "));
  Serial.println(static_cast<unsigned long>(st.gnssInvalidUtc));
  Serial.print(F("  resyncs / poll ms : "));
  Serial.print(static_cast<unsigned long>(st.gnssResyncs));
  Serial.print(F(" / "));
  Serial.println(static_cast<unsigned long>(st.gnssLastPollMs));
  Serial.print(F("  last poll outcome : "));
  if (st.gnssLastOutcome.empty()) {
    Serial.println(F("none"));
  } else {
    Serial.println(st.gnssLastOutcome.c_str());
  }
  Serial.print(F("  GNSS readiness    : "));
  if (st.gnssReadiness.empty()) {
    Serial.println(F("n/a"));
  } else {
    Serial.println(st.gnssReadiness.c_str());
  }
  Serial.print(F("  initial power state: "));
  if (st.gnssInitialPowerState < 0) {
    Serial.println(F("unknown / not reported"));
  } else {
    Serial.println(st.gnssInitialPowerState == 1 ? F("ON") : F("OFF"));
  }
  Serial.print(F("  power-on sent      : "));
  Serial.println(st.gnssPowerOnSent ? F("sent") : F("not sent"));
  Serial.print(F("  power-on outcome   : "));
  if (st.gnssPowerOnOutcome < 0) {
    Serial.println(F("n/a"));
  } else if (st.gnssPowerOnOutcome == 1) {
    Serial.println(F("accepted"));
  } else if (st.gnssPowerOnOutcome == 0) {
    Serial.println(F("REJECTED"));
  } else {
    Serial.println(F("not accepted"));
  }
  Serial.print(F("  READY URC / probe  : "));
  Serial.print(st.gnssReadyUrc ? F("ready-URC") : F("no-URC"));
  Serial.print(F(" / "));
  Serial.println(st.gnssProbeAnswered ? F("probe answered") : F("no probe answer"));
  Serial.print(F("  probe AT+CGPSINFO  : "));
  if (st.gnssProbeCgps < 0) {
    Serial.println(F("n/a"));
  } else if (st.gnssProbeCgps == 1) {
    Serial.println(F("answered"));
  } else if (st.gnssProbeCgps == 0) {
    Serial.println(F("REJECTED (terminal ERROR)"));
  } else {
    Serial.println(F("inconclusive"));
  }
  Serial.print(F("  probe AT+CGNSSINFO : "));
  if (st.gnssProbeCgnss < 0) {
    Serial.println(F("n/a"));
  } else if (st.gnssProbeCgnss == 1) {
    Serial.println(F("answered"));
  } else if (st.gnssProbeCgnss == 0) {
    Serial.println(F("REJECTED (terminal ERROR)"));
  } else {
    Serial.println(F("inconclusive"));
  }
  Serial.print(F("  power-cycle budget : "));
  if (st.gnssRecoveryUsed) {
    Serial.println(F("spent (one controlled recovery already ran)"));
  } else if (st.gnssRecoveryAvailable) {
    Serial.println(F("available (at most ONE per boot)"));
  } else {
    Serial.println(F("disabled / spent"));
  }
  Serial.print(F("  error storm        : "));
  Serial.println(st.gnssErrorStorm ? F("yes (poll stopped early)") : F("no"));

  Serial.println(F("  -- movement filter (coordinate-free) --"));
  Serial.print(F("  last movement     : "));
  if (st.lastMovementDecision.empty()) {
    Serial.println(F("n/a"));
  } else {
    Serial.println(st.lastMovementDecision.c_str());
  }
  Serial.print(F("  anchor / step (m) : "));
  Serial.print(st.lastMovementDistanceM, 1);
  Serial.print(F(" / "));
  Serial.println(st.lastMovementStepM, 1);
  Serial.print(F("  gnss / computed   : "));
  if (st.lastMovementGnssKmh < 0.0) {
    Serial.print(F("n/a"));
  } else {
    Serial.print(st.lastMovementGnssKmh, 1);
  }
  Serial.print(F(" / "));
  if (st.lastMovementComputedKmh < 0.0) {
    Serial.println(F("n/a km/h"));
  } else {
    Serial.print(st.lastMovementComputedKmh, 1);
    Serial.println(F(" km/h"));
  }
  Serial.print(F("  anchored / moved  : "));
  Serial.print(static_cast<unsigned long>(st.stationarySends));
  Serial.print(F(" / "));
  Serial.println(static_cast<unsigned long>(st.movingSends));

  Serial.println(F("  -- initial anchor (coordinate-free) --"));
  Serial.print(F("  anchor            : "));
  if (st.anchor.hasAnchor) {
    Serial.println(F("established (bounded HDOP-weighted mean)"));
  } else {
    Serial.println(F("NOT established yet (nothing is sent until it exists)"));
  }
  Serial.print(F("  outcome           : "));
  if (st.lastAnchorOutcome.empty()) {
    Serial.println(F("n/a"));
  } else {
    Serial.println(st.lastAnchorOutcome.c_str());
  }
  Serial.print(F("  kept / outliers   : "));
  Serial.print(static_cast<unsigned>(st.lastAnchorKept));
  Serial.print(F(" / "));
  Serial.println(static_cast<unsigned>(st.lastAnchorOutliers));
  Serial.print(F("  samples accepted  : "));
  Serial.println(static_cast<unsigned long>(st.anchorSamplesAccepted));
  Serial.print(F("  duplicate times   : "));
  Serial.println(static_cast<unsigned long>(st.anchorDuplicates));
  Serial.print(F("  unmatched         : "));
  Serial.println(static_cast<unsigned long>(st.anchorUnmatched));
  Serial.print(F("  window discards   : "));
  Serial.println(static_cast<unsigned long>(st.anchorDiscards));
  Serial.print(F("  spread (m)        : "));
  Serial.println(st.lastAnchorSpreadM, 1);
  Serial.print(F("  hdop min/mean/max : "));
  if (st.lastAnchorHdopMin < 0.0) {
    Serial.println(F("n/a"));
  } else {
    Serial.print(st.lastAnchorHdopMin, 1);
    Serial.print(F(" / "));
    Serial.print(st.lastAnchorHdopMean, 1);
    Serial.print(F(" / "));
    Serial.println(st.lastAnchorHdopMax, 1);
  }

  Serial.println(F("  -- sampling / recording (coordinate-free, MEASURED) --"));
  Serial.print(F("  readiness cached  : "));
  Serial.println(st.gnssReadyCached ? F("yes (this boot)") : F("no (full flow)"));
  Serial.print(F("  sample interval ms: "));
  Serial.print(static_cast<unsigned long>(st.sampleGapMs));
  Serial.print(F("  (longest gap "));
  Serial.print(static_cast<unsigned long>(st.maxSampleGapMs));
  Serial.println(F(")"));
  Serial.print(F("  samples accepted  : "));
  Serial.println(static_cast<unsigned long>(st.samplesAccepted));
  Serial.print(F("  route records     : "));
  Serial.println(static_cast<unsigned long>(st.routeRecords));
  Serial.print(F("  anchor-filtered   : "));
  Serial.print(static_cast<unsigned long>(st.anchorFilteredRecords));
  Serial.print(F("  / real GNSS fixes "));
  Serial.println(static_cast<unsigned long>(st.realGnssRecords));
  Serial.print(F("  turn records      : "));
  Serial.println(static_cast<unsigned long>(st.turnRecords));
  Serial.print(F("  movement confirms : "));
  Serial.print(static_cast<unsigned long>(st.movementConfirms));
  Serial.print(F("  (last confirm ms "));
  Serial.print(static_cast<unsigned long>(st.lastMovementConfirmMs));
  Serial.println(F(")"));
  Serial.print(F("  queue depth       : "));
  Serial.print(static_cast<unsigned long>(st.queue.count));
  Serial.print(F("  pushed/lost/sent  : "));
  Serial.print(static_cast<unsigned long>(st.queuePushed));
  Serial.print(F(" / "));
  Serial.print(static_cast<unsigned long>(st.queueDropped));
  Serial.print(F(" / "));
  Serial.println(static_cast<unsigned long>(st.queueSent));
  Serial.print(F("  send retries/fails: "));
  Serial.print(static_cast<unsigned long>(st.sendRetries));
  Serial.print(F(" / "));
  Serial.println(static_cast<unsigned long>(st.httpFailures));
  Serial.println(F("  -- unattended tracking: slicing / recovery / hygiene --"));
  Serial.print(F("  GNSS slices       : "));
  Serial.print(static_cast<unsigned long>(st.gnssSlices));
  Serial.print(F("  (bounded attempts "));
  Serial.print(static_cast<unsigned long>(st.gnssAttempts));
  Serial.print(F(", attempt active: "));
  Serial.print(st.gnssAttemptActive ? F("yes") : F("no"));
  Serial.println(F(")"));
  Serial.print(F("  last GNSS UTC (s) : "));
  if (st.lastGnssEpoch == 0) {
    Serial.println(F("never observed"));
  } else {
    Serial.println(static_cast<unsigned long>(st.lastGnssEpoch));
  }
  Serial.print(F("  last send UTC (s) : "));
  if (st.lastHttpEpoch == 0) {
    Serial.println(F("never accepted"));
  } else {
    Serial.println(static_cast<unsigned long>(st.lastHttpEpoch));
  }
  Serial.print(F("  stale records out : "));
  Serial.println(static_cast<unsigned long>(st.queueAged));
  Serial.print(F("  data link         : "));
  Serial.print(st.netReady ? F("verified ready") : F("not verified"));
  Serial.print(F("  (rounds "));
  Serial.print(static_cast<unsigned long>(st.netRounds));
  Serial.print(F(", last "));
  Serial.print(st.lastNetOutcome.empty() ? "n/a" : st.lastNetOutcome.c_str());
  Serial.print(F(" at "));
  Serial.print(st.lastNetStage.empty() ? "n/a" : st.lastNetStage.c_str());
  Serial.println(F(")"));
  if (!st.lastNetReason.empty()) {
    Serial.print(F("  link reason       : "));
    Serial.println(st.lastNetReason.c_str());
  }
  Serial.print(F("  desync recoveries : "));
  Serial.print(static_cast<unsigned>(st.desyncRecoveries));
  Serial.print(F("  (exhausted: "));
  Serial.print(st.desyncRecoveryExhausted ? F("YES -- the blocker is reported")
                                          : F("no"));
  Serial.println(F(")"));
  Serial.print(F("  error class       : "));
  Serial.println(st.lastErrorClass.empty() ? "none" : st.lastErrorClass.c_str());
  Serial.println(F("  -- record selection / send capacity (coordinate-free) --"));
  Serial.print(F("  records selected  : "));
  Serial.print(static_cast<unsigned long>(st.recordsSelected));
  Serial.print(F("  (ELIMINATED/LOST "));
  Serial.print(static_cast<unsigned long>(st.recordsEliminated));
  Serial.print(F(", of which TURN points "));
  Serial.print(static_cast<unsigned long>(st.turnPointsEliminated));
  Serial.println(F(")"));
  Serial.print(F("  not eligible      : "));
  Serial.print(static_cast<unsigned long>(st.recordsDecimated));
  Serial.print(F("  (no new information); movement candidates discarded "));
  Serial.println(static_cast<unsigned long>(st.candidatesDiscarded));
  Serial.print(F("  record interval ms: "));
  Serial.print(static_cast<unsigned long>(st.recordGapMs));
  Serial.print(F("  (longest "));
  Serial.print(static_cast<unsigned long>(st.maxRecordGapMs));
  Serial.println(F(") -- the MEASURED route resolution"));
  Serial.print(F("  send interval used: "));
  Serial.print(static_cast<unsigned long>(st.lastEffectiveSendIntervalSec));
  Serial.print(F(" s; accepted-send gap ms "));
  Serial.print(static_cast<unsigned long>(st.sendGapMs));
  Serial.print(F("  (longest "));
  Serial.print(static_cast<unsigned long>(st.maxSendGapMs));
  Serial.println(F(")"));
  Serial.print(F("  ROUTE TARGET      : "));
  Serial.print(static_cast<unsigned long>(appcfg::TRACK_LOOP_MOVING_SEND_INTERVAL_SEC));
  Serial.print(F(" s while moving -- "));
  if (st.movement.moving) {
    Serial.print(st.routeTargetMet ? F("MET") : F("NOT MET"));
    Serial.print(F(" (misses "));
    Serial.print(static_cast<unsigned long>(st.routeTargetMisses));
    Serial.println(F(")"));
  } else {
    Serial.println(F("n/a (not moving; park cadence)"));
  }
  Serial.print(F("  queue accounting  : pushed "));
  Serial.print(static_cast<unsigned long>(st.queue.pushed));
  Serial.print(F(" = sent "));
  Serial.print(static_cast<unsigned long>(st.queue.popped));
  Serial.print(F(" + held "));
  Serial.print(static_cast<unsigned long>(st.queue.count));
  Serial.print(F(" + dropped "));
  Serial.println(static_cast<unsigned long>(st.queue.dropped));
  if (st.queue.dropped > 0) {
    Serial.print(F("  dropped time span : "));
    Serial.print(static_cast<unsigned long>(st.queue.firstDroppedEpoch));
    Serial.print(F(" .. "));
    Serial.print(static_cast<unsigned long>(st.queue.lastDroppedEpoch));
    Serial.println(F(" (GNSS UTC seconds; 0 = not available)"));
  }
  Serial.print(F("  send duration ms  : "));
  Serial.print(static_cast<unsigned long>(st.lastSendDurationMs));
  Serial.print(F("  (longest "));
  Serial.print(static_cast<unsigned long>(st.maxSendDurationMs));
  Serial.println(F(") = the MEASURED send capacity the record budget obeys"));
  Serial.print(F("  URC wait limit ms : "));
  Serial.println(static_cast<unsigned long>(appcfg::HTTPS_TEST_URC_TIMEOUT_MS));
  Serial.println(F("  NOTE: a send keeps the DOCUMENTED URC timeout (never a shorter"));
  Serial.println(F("  one -- a late answer would desync the channel), so a long send"));
  Serial.println(F("  still PAUSES sampling: the gap is measured above and is NEVER"));
  Serial.println(F("  claimed absent."));
  Serial.println(F("  NOTE: record production is budgeted to ONE per send interval"));
  Serial.println(F("  (the interval rises with the MEASURED send duration), so a"));
  Serial.println(F("  healthy link cannot make the queue grow without bound."));
  Serial.println(F("  NOTE: the recording queue is in RAM ONLY -- a power cut LOSES"));
  Serial.println(F("  every unsent record. A failed send keeps its record (retried)."));
  Serial.println(F("  NOTE: the queue records only what was SAMPLED. The modem has ONE"));
  Serial.println(F("  UART, so a long HTTPS wait blocks the next sample; the resulting"));
  Serial.println(F("  gap is MEASURED above (longest gap) and a sample that was never"));
  Serial.println(F("  taken cannot be recovered later by the queue."));
  Serial.println(F("  NOTE: an accepted HTTP 200 is transport acceptance ONLY; the row in"));
  Serial.println(F("  the server database/map is verified SEPARATELY, never inferred."));

  // MEASURED stack headroom of the calling task (this is the loopTask): kept as a
  // diagnostic so a future stack regression shows up as a NUMBER instead of a
  // silent reboot loop ("Stack canary watchpoint triggered (loopTask)").
  Serial.print(F("  loopTask stack free (min): "));
  Serial.print(static_cast<unsigned long>(uxTaskGetStackHighWaterMark(nullptr)));
  Serial.println(F(" bytes -- MEASURED headroom (0 = it overflowed)"));

  Serial.print(F("  AT channel desync : "));
  Serial.println(st.desynced ? F("YES (stopped; restart the device)") : F("no"));
  Serial.print(F("  reason            : "));
  Serial.println(st.lastReason.c_str());
  Serial.println(F("  NOTE: the coordinate URL, raw GNSS answers, IMEI and secrets are"));
  Serial.println(F("  NEVER logged. An HTTP 200 means the server ACCEPTED the request; the"));
  Serial.println(F("  map record is verified SEPARATELY. Hostname verification is NOT"));
  Serial.println(F("  declared proven here (no negative test has been run on this device)."));
}

static void runTrackLoop() {
  logger::banner(
      "MOTORCYCLE TRACKER - CONTINUOUS TRACKING (no laptop; RSA context 2)");
  Serial.println(F("  UTC + fix come from the module GNSS; NO TIME_REQUEST is used."));
  Serial.println(F("  At most ONE fresh position every 60 s; the web root is checked ONCE."));
  Serial.println(F("  The loop never stops permanently on 'no fix'; it stops on an AT desync."));

  atModem.begin();

  // STACK EVIDENCE (measured on the DEVICE, not assumed): with these two objects
  // as plain LOCALS the 8 KB loopTask stack overflowed --
  //   "Guru Meditation Error: Core 1 panic'ed (Unhandled debug exception)
  //    Debug exception reason: Stack canary watchpoint triggered (loopTask)"
  // and the decoded backtrace was
  //   loopTask -> setup -> runTrackLoop -> tracker::run -> tracker::step ->
  //   AtClient::send -> ArduinoUartStream::write -> UART write (ESP-IDF)
  // i.e. it tripped on the FIRST AT write, because the tracker state is BIG (a
  // fixed 48-record queue plus the anchor/movement state) while the deepest frames
  // of the chain still need the stack. The correct LIFETIME of that state is the
  // whole run, so it lives in STATIC storage and the stack is left to the call
  // chain. The stack size is deliberately NOT enlarged: the big objects simply do
  // not belong on it. `loopTask stack free` in the status block reports the
  // MEASURED headroom.
  static tracker::Config cfgStorage;
  static tracker::Status stStorage;
  tracker::Config& cfg = cfgStorage;
  tracker::Status& st = stStorage;

  cfg.rootUrl = appcfg::TRACK_SERVER_ROOT_URL;
  cfg.ingestUrl = appcfg::TRACK_INGEST_URL;
  cfg.uniqueId = appcfg::TRACK_UNIQUE_ID;
  cfg.sslCfgId = appcfg::TRACK_SSLCFG_ID;
  cfg.caFileName = appcfg::TRACK_CA_FILE_NAME;
  cfg.caPem = tlsctx::kIsrgRootX1Pem;
  cfg.caPemLen = tlsctx::kIsrgRootX1PemLen;
  cfg.cadence.sendIntervalSec = appcfg::TRACK_LOOP_SEND_INTERVAL_SEC;
  cfg.cadence.movingSendIntervalSec = appcfg::TRACK_LOOP_MOVING_SEND_INTERVAL_SEC;
  cfg.cadence.backlogSendIntervalSec = appcfg::TRACK_LOOP_BACKLOG_SEND_INTERVAL_SEC;
  cfg.backlogSendThreshold = appcfg::TRACK_LOOP_BACKLOG_SEND_THRESHOLD;
  cfg.routeTargetSlackMs = appcfg::TRACK_LOOP_ROUTE_TARGET_SLACK_MS;
  cfg.cadence.maxFixAgeSec = appcfg::TRACK_LOOP_MAX_FIX_AGE_SEC;
  cfg.cadence.futureTolSec = appcfg::TRACK_LOOP_FUTURE_TOL_SEC;
  cfg.gnssMaxWaitMs = appcfg::TRACK_LOOP_GNSS_MAX_WAIT_MS;
  cfg.gnssPollIntervalMs = appcfg::TRACK_LOOP_GNSS_POLL_MS;
  cfg.gnssAllowRecovery = appcfg::TRACK_LOOP_GNSS_ALLOW_RECOVERY;
  cfg.gnssMaxResyncs = appcfg::TRACK_LOOP_GNSS_MAX_RESYNCS;
  cfg.gnssResyncTimeoutMs = appcfg::TRACK_LOOP_GNSS_RESYNC_TIMEOUT_MS;
  cfg.gnssResyncTries = appcfg::TRACK_LOOP_GNSS_RESYNC_TRIES;
  // SCHEDULER-LEVEL GNSS SLICING: the <= 10 min attempt cap is
  // TRACK_LOOP_GNSS_MAX_WAIT_MS (set above); slicing only shortens ONE step so a
  // fix-less slice can never hold the send gate for the whole attempt.
  cfg.gnssSliceMs = appcfg::TRACK_LOOP_GNSS_SLICE_MS;
  cfg.gnssSlicePauseMs = appcfg::TRACK_LOOP_GNSS_SLICE_PAUSE_MS;
  // OPT-IN no-fix cross-check (DIAGNOSTIC ONLY): while +CGPSINFO says "no fix",
  // ALSO ask the SEPARATE +CGNSSINFO command (bounded + rate limited) and print
  // ONE coordinate-free comparison line. Nothing from the probe is ever used.
  cfg.gnssNoFixCgnssProbe = appcfg::TRACK_LOOP_GNSS_NOFIX_CGNSS_PROBE;
  cfg.gnssNoFixCgnssProbeIntervalMs =
      appcfg::TRACK_LOOP_GNSS_NOFIX_CGNSS_INTERVAL_MS;
  cfg.gnssNoFixCgnssProbeMax = appcfg::TRACK_LOOP_GNSS_NOFIX_CGNSS_MAX;
  // EXPERIMENTAL quality policy (default strict): see config.h.
  cfg.allowFairQuality = appcfg::TRACK_LOOP_ALLOW_FAIR_QUALITY;
  cfg.fairQualityMaxHdop = appcfg::TRACK_LOOP_FAIR_MAX_HDOP;
  cfg.fairQualityMaxPdop = appcfg::TRACK_LOOP_FAIR_MAX_PDOP;
  // PERIODIC STATUS: keep the policy/counters/stack observable while RUNNING.
  cfg.statusIntervalMs = appcfg::TRACK_LOOP_STATUS_INTERVAL_MS;
  // PERSISTENT event-log SUMMARY: MUCH rarer than the console status line. The
  // actual RETENTION COVERAGE is whatever the measured write rate yields on the
  // device -- it is NOT assumed here and no hours estimate is derived from the
  // ring capacity alone (see the class-aware overflow policy in event_log.h).
  cfg.eventLogSummaryIntervalMs =
      appcfg::TRACK_LOOP_EVENTLOG_SUMMARY_INTERVAL_MS;
  // A queued record is history, not an unlimited claim of freshness.
  cfg.maxQueuedAgeSec = appcfg::TRACK_MAX_QUEUED_AGE_SEC;
  // Bounded NETWORK recovery: standard 3GPP commands on the EXISTING context; NO
  // modem reset and NO APN write (TRACK_APN is empty by default).
  cfg.netRecoveryEnabled = true;
  cfg.netPlan.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  cfg.netPlan.retries = 1;
  cfg.netPlan.maxAttachTries = appcfg::TRACK_NET_MAX_ATTACH_TRIES;
  cfg.netPlan.maxActivateTries = appcfg::TRACK_NET_MAX_ACTIVATE_TRIES;
  cfg.netPlan.pauseMs = appcfg::TRACK_NET_ACTION_PAUSE_MS;
  cfg.netPlan.maxRoundMs = appcfg::TRACK_NET_ROUND_TIMEOUT_MS;
  cfg.netPlan.apn = appcfg::TRACK_APN;
  cfg.netPlan.allowPdpDefine = (appcfg::TRACK_APN[0] != '\0');
  // Bounded DESYNC recovery for unattended tracking (never a blind command and no
  // GPIO/power-cycle). If every round fails the loop stops and REPORTS the blocker.
  cfg.desyncRecoveryRounds = appcfg::TRACK_DESYNC_RECOVERY_ROUNDS;
  cfg.desyncRecoveryBackoffMs = appcfg::TRACK_DESYNC_RECOVERY_BACKOFF_MS;
  cfg.fixRetryIntervalMs = appcfg::TRACK_LOOP_FIX_RETRY_INTERVAL_MS;
  cfg.backoffBaseMs = appcfg::TRACK_LOOP_BACKOFF_BASE_MS;
  cfg.backoffCapMs = appcfg::TRACK_LOOP_BACKOFF_CAP_MS;
  cfg.maxSleepMs = appcfg::TRACK_LOOP_SLEEP_CAP_MS;
  cfg.rootCheckAtStartup = appcfg::TRACK_LOOP_ROOT_CHECK_AT_STARTUP;
  cfg.anchorRadiusM = appcfg::TRACK_LOOP_ANCHOR_RADIUS_M;
  cfg.gnssMoveSpeedKmh = appcfg::TRACK_LOOP_GNSS_MOVE_SPEED_KMH;
  cfg.computedMoveMinKmh = appcfg::TRACK_LOOP_COMPUTED_MOVE_MIN_KMH;
  cfg.pairMinM = appcfg::TRACK_LOOP_PAIR_MIN_M;
  cfg.clusterMaxM = appcfg::TRACK_LOOP_CLUSTER_MAX_M;
  cfg.movingExitKmh = appcfg::TRACK_LOOP_MOVING_EXIT_KMH;
  cfg.relocateMinM = appcfg::TRACK_LOOP_RELOCATE_MIN_M;
  cfg.relocateClusterM = appcfg::TRACK_LOOP_RELOCATE_CLUSTER_M;
  cfg.relocateBearingSpreadDeg = appcfg::TRACK_LOOP_RELOCATE_BEARING_SPREAD_DEG;
  cfg.relocateMinSpanSec = appcfg::TRACK_LOOP_RELOCATE_MIN_SPAN_SEC;
  cfg.sampleIntervalMs = appcfg::TRACK_LOOP_SAMPLE_INTERVAL_MS;
  cfg.recordIntervalParkMs = appcfg::TRACK_LOOP_RECORD_INTERVAL_MS;
  cfg.recordIntervalMovingMs = appcfg::TRACK_LOOP_RECORD_INTERVAL_MOVING_MS;
  cfg.recordBurstCredits = appcfg::TRACK_LOOP_RECORD_BURST;
  cfg.recordMinDistanceM = appcfg::TRACK_LOOP_RECORD_MIN_DIST_M;
  cfg.recordTurnPoints = appcfg::TRACK_LOOP_RECORD_TURN_POINTS;
  cfg.recordHighWaterMark = appcfg::TRACK_LOOP_RECORD_HIGH_WATER;
  cfg.movingSampleIntervalMs = appcfg::TRACK_LOOP_MOVING_SAMPLE_INTERVAL_MS;
  cfg.turnMinStepM = appcfg::TRACK_LOOP_TURN_MIN_STEP_M;
  cfg.turnMinSpeedKmh = appcfg::TRACK_LOOP_TURN_MIN_SPEED_KMH;
  cfg.turnMinBearingDeltaDeg = appcfg::TRACK_LOOP_TURN_MIN_BEARING_DELTA_DEG;
  // Initial-anchor estimation: five DISTINCT-GNSS-time quality samples, robust
  // outlier rejection, bounded HDOP-weighted mean. See config.h for the rationale.
  cfg.anchor.sampleGoal = appcfg::TRACK_ANCHOR_SAMPLE_GOAL;
  cfg.anchor.minKept = appcfg::TRACK_ANCHOR_MIN_KEPT;
  cfg.anchor.outlierFloorM = appcfg::TRACK_ANCHOR_OUTLIER_FLOOR_M;
  cfg.anchor.madK = appcfg::TRACK_ANCHOR_MAD_K;
  cfg.anchor.maxSpreadM = appcfg::TRACK_ANCHOR_MAX_SPREAD_M;
  cfg.anchor.hdopFloor = appcfg::TRACK_ANCHOR_HDOP_FLOOR;
  cfg.anchor.hdopCeil = appcfg::TRACK_ANCHOR_HDOP_CEIL;
  cfg.anchor.maxWeightFraction = appcfg::TRACK_ANCHOR_MAX_WEIGHT_FRACTION;
  cfg.anchor.windowMs = appcfg::TRACK_ANCHOR_WINDOW_MS;
  cfg.commandTimeoutMs = appcfg::AT_TIMEOUT_CMD_MS;
  cfg.powerTimeoutMs = appcfg::AT_TIMEOUT_POWER_MS;
  cfg.urcTimeoutMs = appcfg::HTTPS_TEST_URC_TIMEOUT_MS;
  cfg.promptTimeoutMs = appcfg::HTTPS_TEST_PROMPT_TIMEOUT_MS;
  cfg.certDownTimeoutMs = appcfg::HTTPS_TEST_CCERTDOWN_TIMEOUT_MS;
  cfg.retries = 1;

  // --- PERSISTENT run state: the BOOT transition ----------------------------
  // Loaded BEFORE the first cycle and refreshed on SIGNIFICANT TRANSITIONS only
  // (bounded write rate). The boot count, the reset reason and the short build
  // stamp are exactly what makes the NEXT silent outage explainable -- the missing
  // persistent log is why yesterday's four-hour gap could not be attributed.
  g_prefsOk = g_prefs.begin("tracker", /*readOnly=*/false);
  if (g_prefsOk) {
    const String stored = g_prefs.getString("state", String());
    (void)runstate::decode(std::string(stored.c_str()), g_record);
  } else {
    g_record.lastError = runstate::ErrorClass::Storage;
    Serial.println(F("  [state] NVS unavailable: the run record cannot be persisted"));
  }
  const uint32_t previousBoot = g_record.bootCount;  // the boot BEFORE this one
  ++g_record.bootCount;
  g_record.lastResetReason = static_cast<int>(esp_reset_reason());
  std::snprintf(g_record.firmware, sizeof(g_record.firmware), "%s", kBuildStamp);
  Serial.println(F("  -- PERSISTENT run state (loaded before this boot) --"));
  Serial.print(F("  boot count        : "));
  Serial.println(static_cast<unsigned long>(g_record.bootCount));
  Serial.print(F("  last reset reason : "));
  Serial.print(g_record.lastResetReason);
  Serial.print(F(" ("));
  Serial.print(resetReasonText(g_record.lastResetReason));
  Serial.println(F(")"));
  Serial.print(F("  firmware stamp    : "));
  Serial.println(kBuildStamp);
  Serial.print(F("  last GNSS UTC     : "));
  if (g_record.lastGnssEpoch == 0) {
    Serial.println(F("never observed"));
  } else {
    Serial.println(static_cast<unsigned long>(g_record.lastGnssEpoch));
  }
  Serial.print(F("  last accepted send: "));
  if (g_record.lastHttpEpoch == 0) {
    Serial.println(F("never accepted"));
  } else {
    Serial.print(static_cast<unsigned long>(g_record.lastHttpEpoch));
    Serial.print(F(" (HTTP status "));
    Serial.print(g_record.lastHttpStatus);
    Serial.println(F(")"));
  }
  Serial.print(F("  last error class  : "));
  Serial.println(runstate::errorClassText(g_record.lastError));
  Serial.println(F("  NOTE: written ONLY on significant transitions, at most once"));
  Serial.println(F("  per minute -- never per poll and never per stage (no NVS wear)."));
  persistRunState("boot");

  // --- PERSISTENT EVENT LOG: open the ring and record the BOOT transition ----
  // A fixed-capacity ring in the EXISTING NVS partition (no partition change, no
  // erase). It carries a SHORT history so a later reader can attribute an outage
  // the run-state record alone cannot explain. The previous/current sessions are
  // separated by the fixed boot index carried in EVERY record.
  g_evOk = g_nvsEvents.begin();
  if (g_evOk) {
    (void)previousBoot;
    g_eventLog.begin(g_nvsEvents, evNowMs, evNowUs, g_record.bootCount);
    // The log OWNS the SPARSE cadence: a repeated state is persisted at most once
    // per this interval, so a steady no-fix/acquire loop does NOT write a summary
    // every cycle. (setOptions AFTER begin so it is not reset.)
    {
      eventlog::Log::Options lopts;
      lopts.minWriteGapMs = 250;
      lopts.summaryIntervalMs = appcfg::TRACK_LOOP_EVENTLOG_SUMMARY_INTERVAL_MS;
      lopts.summaryIntervalEnabled = true;
      g_eventLog.setOptions(lopts);
    }
    {
      eventlog::Event be;
      be.kind = eventlog::Kind::Boot;
      be.uptimeMs = nowMs();
      be.coalescable = false;
      std::snprintf(be.detail, sizeof(be.detail), "rst=%d fw=%s",
                    g_record.lastResetReason, kBuildStamp);
      g_eventLog.append(be);

      eventlog::Event pe;
      pe.kind = eventlog::Kind::Policy;
      pe.uptimeMs = nowMs();
      pe.coalescable = false;
      std::snprintf(pe.detail, sizeof(pe.detail), "quality=%s",
                    appcfg::TRACK_LOOP_ALLOW_FAIR_QUALITY ? "EXPERIMENTAL"
                                                          : "STRICT");
      g_eventLog.append(pe);
    }
    Serial.println(F("  -- PERSISTENT event log (NVS ring; coordinate-free) --"));
    Serial.print(F("  ring capacity     : "));
    Serial.println(static_cast<unsigned>(eventlog::kCapacity));
    Serial.print(F("  records carried   : "));
    Serial.println(static_cast<unsigned>(g_eventLog.count()));
    // CLASS-AWARE OVERFLOW: state how many records of each class are held, so the
    // (summary / event / critical) split is observable on a running device.
    Serial.print(F("  by class          : critical "));
    Serial.print(static_cast<unsigned>(
        g_eventLog.classCount(eventlog::RecordClass::Critical)));
    Serial.print(F(" / event "));
    Serial.print(static_cast<unsigned>(
        g_eventLog.classCount(eventlog::RecordClass::Event)));
    Serial.print(F(" / summary "));
    Serial.println(static_cast<unsigned>(
        g_eventLog.classCount(eventlog::RecordClass::Summary)));
    const std::string prev = g_eventLog.previousSessionSummary(g_record.bootCount);
    if (!prev.empty()) {
      Serial.print(F("  previous session  : "));
      Serial.println(prev.c_str());
    } else {
      Serial.println(F("  previous session  : (none recorded)"));
    }
    Serial.print(F("  this boot index   : "));
    Serial.println(static_cast<unsigned long>(g_eventLog.bootIndex()));
    Serial.println(F("  read the full log with the console command LOG_DUMP"));
    Serial.println(F("  (never forwarded to the modem; reading never erases)."));
    cfg.eventLog = &g_eventLog;
    // Per-cycle hook: poll the console AND advance the log's sparse cadence.
    cfg.onTick = [](void*) {
      pollLogConsole();
      g_eventLog.tick();
    };
  } else {
    Serial.println(F("  [log] NVS unavailable: the event log cannot be persisted"));
  }

  // --- HEALTH REPORT: runtime credential, still DISABLED --------------------
  // The endpoint constants are EMPTY and HEALTH_SEND_ENABLED is false, so the
  // transport reports Disabled/NotConfigured and transmits NOT ONE AT byte.
  // Nothing here fills a URL, and nothing turns the feature on.
  //
  // The credential is obtained at RUN TIME from the SEPARATE "mhcred" NVS
  // namespace, READ-ONLY (see health_credentials.h): it is never a config value,
  // never a firmware constant, never logged, never in Status/LOG_DUMP and never
  // part of the query. A missing/empty/over-long/injectable value simply makes
  // the provider fail, which blocks the send before any AT byte.
  //
  // NOTE: NVS is plain flash storage here. Flash encryption has NOT been
  // verified on this device, so this is NOT an "encrypted vault".
  cfg.healthReportEnabled = appcfg::HEALTH_SEND_ENABLED;
  cfg.healthPlan.enabled = appcfg::HEALTH_SEND_ENABLED;
  cfg.healthPlan.url = appcfg::HEALTH_URL;
  cfg.healthPlan.allowedHost = appcfg::HEALTH_HOST;
  cfg.healthPlan.allowedPort = appcfg::HEALTH_PORT;
  cfg.healthPlan.sslCfgId = appcfg::HEALTH_SSLCFG_ID;
  cfg.healthPlan.urcTimeoutMs = appcfg::HEALTH_URC_TIMEOUT_MS;
  cfg.healthPlan.credentialProvider = &healthcred::provideFn;
  cfg.healthPlan.credentialCtx = &healthcred::deviceStore();

  // run() loops FOREVER: a desync now COOLS DOWN and retries the same bounded
  // recovery, so it no longer returns there (no reboot loop, no permanent stop).
  // It returns ONLY on a TERMINAL blocker (AuthBlocked) or an unreachable state.
  // `st` is the STATIC tracker state declared at the top of this function.
  g_status = &st;  // the stage callback reads the LIVE state for the record
  tracker::run(atModem, nowMs, delayMs, cfg, st, trackStage, nullptr);
  g_status = nullptr;
  persistRunState("tracking stopped (waiting for a restart)");

  // Close the event log: record a STORAGE event ONLY if the persistent store
  // itself ever failed, then flush the pending summary. Both are best-effort and
  // NEVER fatal (a storage failure must not stop tracking or reboot anything).
  if (g_evOk) {
    const eventlog::Stats& es = g_eventLog.stats();
    if (es.writeErrors > 0) {
      eventlog::Event se;
      se.kind = eventlog::Kind::Storage;
      se.uptimeMs = nowMs();
      se.coalescable = false;
      std::snprintf(se.detail, sizeof(se.detail), "writeErrors=%lu",
                    static_cast<unsigned long>(es.writeErrors));
      g_eventLog.append(se);
    }
    g_eventLog.flush();
    Serial.print(F("  event-log writes/errors/overwritten: "));
    Serial.print(static_cast<unsigned long>(g_eventLog.stats().writes));
    Serial.print(F(" / "));
    Serial.print(static_cast<unsigned long>(g_eventLog.stats().writeErrors));
    Serial.print(F(" / "));
    Serial.println(static_cast<unsigned long>(g_eventLog.stats().overwritten));
    // SPARSE-RATE + LOSS counters: how many summary windows were persisted (not
    // one per repeat), and how the evictions broke down by class.
    Serial.print(F("  event-log summaryWrites/evicted(c/e/s)/poolDropped: "));
    Serial.print(static_cast<unsigned long>(g_eventLog.stats().summaryWrites));
    Serial.print(F(" / "));
    Serial.print(static_cast<unsigned long>(g_eventLog.stats().criticalEvicted));
    Serial.print('c');
    Serial.print(static_cast<unsigned long>(g_eventLog.stats().eventEvicted));
    Serial.print('e');
    Serial.print(static_cast<unsigned long>(g_eventLog.stats().summaryEvicted));
    Serial.print('s');
    Serial.print(F(" / "));
    Serial.println(static_cast<unsigned long>(g_eventLog.stats().summaryDropped));
    // PENDING LOSS BOUND visibility: the oldest still-unpersisted window and the
    // counters that widen it (a failed write, or an incoming record with no
    // allowed victim). The "<= summary interval" bound is a TARGET, not a promise.
    Serial.print(F("  event-log oldestPendingAgeMs/writeErrors/dropped: "));
    Serial.print(static_cast<unsigned long>(g_eventLog.oldestPendingAgeMs()));
    Serial.print(F(" / "));
    Serial.print(static_cast<unsigned long>(g_eventLog.stats().writeErrors));
    Serial.print(F(" / "));
    Serial.println(static_cast<unsigned long>(g_eventLog.stats().dropped));
    Serial.print(F("  event-log last/max write us: "));
    Serial.print(static_cast<unsigned long>(g_eventLog.stats().lastWriteUs));
    Serial.print(F(" / "));
    Serial.println(static_cast<unsigned long>(g_eventLog.stats().maxWriteUs));
  }
  printTrackStatus(st, tracker::Step::Desynced);
  if (st.authBarrierTripped) {
    logger::note("Tracking stopped TERMINALLY: an UNVERIFIED authorized-header "
                 "modem state blocks sending. Restart the device.");
  } else {
    logger::note("Tracking stopped: an explicit terminal blocker. Restart the device.");
  }
}
#endif  // DIAG_TRACK_LOOP

void setup() {
  Serial.begin(appcfg::CONSOLE_BAUD);
  delay(1500);  // let the USB-UART bridge and the serial monitor settle

#if defined(DIAG_SENSOR_ADXL345) && DIAG_SENSOR_ADXL345
  // INDEPENDENT sensor test: it has its OWN banner and its OWN report, and it
  // deliberately does NOT print the modem environment or start any modem/AT/
  // HTTP/tracker path -- a sensor fault must stay separable from those.
  sensortest::run();
#else
  printEnvironment();

#if defined(DIAG_TRACK_LOOP) && DIAG_TRACK_LOOP
  runTrackLoop();
#elif defined(DIAG_TRACK_TEST) && DIAG_TRACK_TEST
  runTrackTest();
#elif defined(DIAG_HTTPS_TEST) && DIAG_HTTPS_TEST
  runHttpsDiagnostic();
#elif defined(DIAG_USERDATA_PROBE) && DIAG_USERDATA_PROBE
  runUserdataProbe();
#else
  diag::Report report;
  diag::runAll(atModem, report);
  diag::printSummary(report);

  Serial.println();
  Serial.println(F("Diagnostics finished. This sketch runs once per boot and does not loop."));
  Serial.println(F("Next step: follow docs/device-test-checklist.md to record the results."));
#endif
#endif  // DIAG_SENSOR_ADXL345
}

void loop() {
  // Intentionally empty: the diagnostic runs once per boot.
  delay(1000);
}
