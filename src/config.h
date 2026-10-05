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
// commands on the SAME UART used for everything else. The diagnostic runs a
// BOUNDED investigation that separates a QUERY/software problem from a
// SATELLITE-signal problem:
//   1. AT+CGNSSPWR?   reads the GNSS power state;
//   2. AT+CGNSSPWR=1  powers the engine on when it is not already on;
//   3. AT+CGPSINFO and AT+CGNSSINFO are queried SEPARATELY, so their support
//      and fix results stay distinct (the two names differ by three letters and
//      are easy to confuse);
//   4. AT+CGNSSPORTSWITCH=0,1 routes NMEA to the UART the ESP32 is on, THEN
//      AT+CGNSSTST=1 starts raw NMEA output, which is listened to for at most
//      GNSS_NMEA_LISTEN_MS. AT+CGNSSTST=0 is ALWAYS sent afterwards -- on every
//      exit and error path -- to stop the stream (re-verified in every case);
//   5. if still no fix, GNSS is left ON and both queries are repeated at most
//      GNSS_FIX_MAX_ROUNDS times, GNSS_FIX_ROUND_INTERVAL_MS apart, inside ONE
//      hard absolute deadline: GNSS power-on + GNSS_FIX_RETRY_BUDGET_MS (10 min).
//      The loop is bounded by BOTH the round cap and a millis() end time, so it
//      can never run forever.
// Position coordinates are NEVER logged: only fix status and satellite counts
// are kept and reported.
//
// BOUNDED WORST CASE (every wait is bounded; the firmware never blocks forever).
// The GNSS fix search shares ONE absolute deadline: GNSS power-on +
// GNSS_FIX_RETRY_BUDGET_MS. The earlier GNSS steps already consume part of that
// budget, and the loop checks the millis() deadline before every round and clips
// its wait to the remaining time, so the search can never run past it:
//   power-state query : AT_TIMEOUT_CMD_MS   x (1 + 1 retry)    = 10 s
//   power-on          : AT_TIMEOUT_POWER_MS x (1 + 1 retry)    = 30 s
//   READY URC wait    : GNSS_READY_WAIT_MS                     = 15 s
//   readiness probes  : GNSS_READY_PROBE_TIMEOUT_MS x2 commands
//                       x GNSS_READY_MAX_PROBES                 = 30 s
//   recovery (<= 1x)  : power off (5 s) + confirm (<=2 x 5 s)
//                       + power on (15 s) + READY wait (15 s)   = 45 s
//   AT+CGPSINFO query : AT_TIMEOUT_CMD_MS   x (1 + 1 retry)    = 10 s
//   AT+CGNSSINFO query: AT_TIMEOUT_CMD_MS   x (1 + 1 retry)    = 10 s
//   port switch       : AT_TIMEOUT_CMD_MS   x (1 + 1 retry)    = 10 s
//   NMEA listen       : GNSS_NMEA_LISTEN_MS                    = 30 s
//   NMEA stop         : AT_TIMEOUT_CMD_MS                      =  5 s
//   fix search loop   : bounded by GNSS_FIX_RETRY_BUDGET_MS     = 600 s (10 min)
//   ---------------------------------------------------------------------
//   GNSS read-only + fix search total from power-on            <= 600 s (10 min)
//
// The whole GNSS section (including the ready flow and the recovery power-cycle)
// shares the SINGLE absolute deadline above, so it can never exceed 10 minutes.
constexpr uint32_t GNSS_NMEA_LISTEN_MS  = 30000;  // max NMEA listen window (30 s)

// Bounded GNSS fix-retry loop (only used when no fix was found after the NMEA
// listen). The loop is capped by BOTH a round count and a total time budget, so
// it can never run forever.
constexpr uint8_t  GNSS_FIX_MAX_ROUNDS        = 20;      // hard round cap
constexpr uint32_t GNSS_FIX_ROUND_INTERVAL_MS = 30000;   // ~30 s between rounds
constexpr uint32_t GNSS_FIX_RETRY_BUDGET_MS   = 600000;  // <= 10 min from GNSS power-on

// --- GNSS ready-flow limits (bounded; the engine must be READY first) --------
// After AT+CGNSSPWR=1 the module emits the asynchronous URC "+CGNSSPWR: READY!".
// A terminal OK on the power command only means "accepted", so the diagnostic
// waits a BOUNDED time for the READY URC and, if it was missed, re-queries the
// power state and probes BOTH fix commands a bounded number of times. Only then
// does it decide whether the engine is ready. Every value below caps the flow so
// it can never block; see the worst-case table above.
constexpr uint32_t GNSS_READY_WAIT_MS        = 15000;  // max wait for the READY URC
constexpr uint32_t GNSS_READY_PROBE_TIMEOUT_MS = 5000; // per probe command timeout
constexpr uint8_t  GNSS_READY_MAX_PROBES     = 3;      // hard probe-round cap
constexpr uint32_t GNSS_POWEROFF_CONFIRM_MS  = 5000;   // per OFF-confirm query
constexpr uint8_t  GNSS_POWEROFF_MAX_TRIES   = 2;      // hard OFF-confirm re-query cap
constexpr bool     GNSS_RECOVERY_ALLOWED     = true;   // ONE controlled power-cycle, max

// --- Internet transport check (READ-ONLY HTTP status) ----------------------
// A small, bounded test of REAL packet-data internet access. It runs ONLY when
// AT+CGATT? reports "attached" AND at least one AT+CGACT context is active; it
// never writes/changes the APN and never activates/deactivates a context.
//
// It sends a single GET to a fixed public URL and reads ONLY the HTTP status code
// and the response LENGTH -- the HTTP response body is not read from the modem or
// printed by the ESP32, and no IMEI, coordinate, APN or other user data is sent.
// Flow:
//   AT+HTTPINIT -> AT+HTTPPARA="URL",<url> -> AT+HTTPACTION=0
//   -> wait for the +HTTPACTION URC (bounded by HTTP_URC_TIMEOUT_MS)
//   -> AT+HTTPTERM (always, on every success/error path).
// Every wait is bounded, so the check can never hang.
constexpr const char* HTTP_TEST_URL       = "http://example.com/";
constexpr uint32_t    HTTP_URC_TIMEOUT_MS = 30000;  // max wait for +HTTPACTION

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
