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

#include "arduino_at_stream.h"
#include "at_client.h"
#include "config.h"
#include "diagnostics.h"
#include "logger.h"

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
  Serial.println(F("  Scope      : diagnostics only (no tracking / HTTP / relay)."));
  Serial.println(F("  Scope note : PASS/FAIL/SKIP/UNKNOWN -- an unanswered check is"));
  Serial.println(F("               reported as SKIP or UNKNOWN, never as a false PASS."));
}

void setup() {
  Serial.begin(appcfg::CONSOLE_BAUD);
  delay(1500);  // let the USB-UART bridge and the serial monitor settle

  printEnvironment();

  diag::Report report;
  diag::runAll(atModem, report);
  diag::printSummary(report);

  Serial.println();
  Serial.println(F("Diagnostics finished. This sketch runs once per boot and does not loop."));
  Serial.println(F("Next step: follow docs/device-test-checklist.md to record the results."));
}

void loop() {
  // Intentionally empty: the diagnostic runs once per boot.
  delay(1000);
}
