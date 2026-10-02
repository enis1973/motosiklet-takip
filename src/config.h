#pragma once

#include <Arduino.h>

// ---------------------------------------------------------------------------
// Hardware configuration for the Waveshare ESP32-S3-A7670E-4G
// (ESP32-S3R8 + A7670E Cat-1 4G module).
//
// Every hardware value below is taken from an OFFICIAL Waveshare source.
// See docs/hardware-verification.md for the exact URLs, board revisions
// (V1 / V2) and documents each value was verified against.
//
// RULE: do NOT add "guessed" pins here. If a value cannot be verified for
// this board, leave it disabled and record it as unverified in the docs.
//
// NOTE (this revision): the pins, baud rate and flash settings below are
// UNCHANGED. Only the AT robustness limits and their documentation were added.
// ---------------------------------------------------------------------------

namespace appcfg {

// --- Modem UART (ESP32-S3 <-> A7670E) --------------------------------------
// Verified for BOTH board revisions (V1 and V2):
//   ESP32-S3 GPIO17 = UART RX  (from module TX)
//   ESP32-S3 GPIO18 = UART TX  (to   module RX)
//   115200 baud, 8 data bits, no parity, 1 stop bit, no flow control.
// The module side is 1.8 V and is level-shifted on-board by a
// TXB0104PWR (U14); never wire the ESP32 straight to the module pins.
constexpr int      MODEM_UART_RX_PIN = 17;
constexpr int      MODEM_UART_TX_PIN = 18;
constexpr uint32_t MODEM_UART_BAUD   = 115200;

// --- Serial monitor --------------------------------------------------------
// On-board CH343 USB-to-UART bridge (ESP32-S3 UART0). 115200 8N1.
constexpr uint32_t CONSOLE_BAUD = 115200;

// --- Timeouts and retries (bounded: the firmware never waits forever) ------
constexpr uint32_t AT_TIMEOUT_SHORT_MS   = 2000;   // "AT", "ATE0"
constexpr uint32_t AT_TIMEOUT_CMD_MS     = 5000;   // ordinary AT queries
constexpr uint32_t AT_TIMEOUT_POWER_MS   = 15000;  // AT+CGNSSPWR=1
constexpr uint8_t  AT_MAX_RETRIES        = 3;      // per command (bounded)
constexpr uint8_t  MODEM_WAKEUP_TRIES    = 5;      // "AT" handshake attempts
constexpr uint32_t MODEM_WAKEUP_DELAY_MS = 1000;

// --- AT framing / robustness limits ----------------------------------------
// These bound the AT client when the modem misbehaves (a stuck line, an
// endlessly streaming answer, a very long line). They change NO pin, baud or
// flash setting.
//   * AT_LINE_MAX_BYTES      : a single response line is capped; exceeding it
//                              aborts the exchange with an explicit error (a
//                              partial answer is never treated as success).
//   * AT_RESPONSE_MAX_BYTES  : the whole collected answer is capped likewise.
//   * AT_LINE_SILENCE_MS     : a command is only sent after the line has been
//                              quiet for this long, so a delayed answer from a
//                              previous command cannot be mis-read as this
//                              command's result.
//   * AT_LINE_SILENCE_MAX_MS : if silence cannot be reached within this time,
//                              the exchange STOPS with a BusyLine error.
//   * AT_RETRY_CAP           : absolute cap on extra attempts per command
//                              (also prevents any retry-counter overflow).
constexpr size_t   AT_LINE_MAX_BYTES      = 256;
constexpr size_t   AT_RESPONSE_MAX_BYTES  = 1024;
constexpr uint32_t AT_LINE_SILENCE_MS     = 300;
constexpr uint32_t AT_LINE_SILENCE_MAX_MS = 3000;
constexpr uint8_t  AT_RETRY_CAP           = 8;

// --- GNSS ------------------------------------------------------------------
// The A7670E has an integrated GNSS engine and is controlled through AT
// commands on the SAME UART used for everything else. Fix data is read with
// AT+CGPSINFO (+ optional AT+CGNSSINFO) so the AT channel stays clean; raw
// NMEA streaming (AT+CGNSSTST / AT+CGNSSPORTSWITCH) is intentionally NOT
// enabled by this diagnostic release.
//
// BOUNDED WORST CASE -- the documented wait is NOT just
// GNSS_FIX_ATTEMPTS x GNSS_FIX_INTERVAL_MS, because every poll is itself an AT
// command with its own timeout and retry. Full arithmetic is in
// docs/hardware-verification.md, section 5.1:
//
//   power-on  : AT_TIMEOUT_POWER_MS x (1 + 1 retry)      = 30 s
//   per poll  : AT_TIMEOUT_CMD_MS   x (1 + 1 retry)      = 10 s
//               + GNSS_FIX_INTERVAL_MS                   =  6 s
//   8 polls   : 8 x (10 s + 6 s)                         = 128 s
//   optional AT+CGNSSINFO poll                           = 10 s
//   silence guards (AT_LINE_SILENCE_MAX_MS, worst case)  =  ~6 s
//   ------------------------------------------------------------
//   total                                                ~ 174 s  (~3 min)
constexpr uint8_t  GNSS_FIX_ATTEMPTS    = 8;      // bounded polling attempts
constexpr uint32_t GNSS_FIX_INTERVAL_MS = 6000;   // pause between polls

// --- Modem power control (DELIBERATELY NOT ENABLED) ------------------------
// In hardware the modem is switched with the "4G" DIP switch on the back of
// the board (OFF = module powered down).
// Waveshare also documents SOFTWARE control, but the exact GPIO is given
// inconsistently across official sources:
//   * FAQ (this product)      : "GPIO33 or GPIO22" (example snippet uses 33)
//   * V2 GNSS Arduino example : pinMode(21, OUTPUT); digitalWrite(21, HIGH)
// Because these sources disagree, the pin is NOT verified for a given board
// revision. Per the project rules we must not enable unverified hardware
// settings, so this firmware drives NO power pin. Leave the "4G" DIP switch
// ON and simply repower the board.
// Only set MODEM_POWER_PIN to a GPIO after you have confirmed it against the
// schematic of YOUR board revision.
constexpr int MODEM_POWER_PIN          = -1;      // -1 = disabled (do not drive)
constexpr int MODEM_POWER_ACTIVE_LEVEL = HIGH;

// --- Privacy ----------------------------------------------------------------
// The IMEI is masked in the serial log by default (first 4 + last 2 digits).
// Only switch this on for a private, local debug session.
// Note: even with masking on-by-default, IMEI-like digit runs are redacted
// from EVERY raw modem line before it is printed.
constexpr bool REVEAL_IMEI_IN_LOG = false;

}  // namespace appcfg
