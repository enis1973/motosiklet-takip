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

// --- ADXL345 (HW-614) SENSOR TEST: I2C + interrupt pins ---------------------
// These pins belong to the OPT-IN sensor-test environment ONLY; no other
// environment uses them, and the tracker environment is untouched.
//
// Selection was made from the OFFICIAL pin tables in docs/hardware-verification.md
// (they cover BOTH board revisions) -- nothing here is assumed:
//   * GPIO17 / GPIO18  modem UART RX/TX (the tracker's only UART)   -> excluded
//   * GPIO19 / GPIO20  ESP32 native USB routed to the modem mux     -> excluded
//   * GPIO2  / GPIO3   o-board MAX17048 gauge I2C on V1 (Wire 3,2)  -> excluded
//   * GPIO15 / GPIO16  the same gauge on V2 (Wire 15,16)            -> excluded
//   * GPIO4 / 5 / 6 / 46  TF-card SDMMC (CLK/CMD/DATA/CD)           -> excluded
//   * GPIO21 / 22 / 33    UNVERIFIED modem-POWER-control candidates
//                         (official sources disagree; V1 ties 33 to BAT_SET)
//                                                                    -> excluded
//   * GPIO38           on-board WS2812B RGB LED                     -> excluded
//   * GPIO43 / GPIO44  UART0 to the on-board CH343 console          -> excluded
//   * GPIO26..32 (SPI flash) and GPIO33..37 (octal PSRAM, if fitted) are
//     reserved by the CHIP; GPIO0 / GPIO45 are the ESP32-S3 strapping pins
//                                                                    -> excluded
//
// Outcome for the candidates the task named (checked, NOT assumed):
//   GPIO1  -- EXCLUDED. It is not listed as used by the tables available offline,
//             BUT it may be wired to the on-board BATTERY-ADC / voltage-divider
//             sense net on this board revision. That role is NOT verified
//             offline, so driving I2C on it could disturb an analogue
//             measurement -> it is NOT used.
//   GPIO2  -- DOCUMENTED as the V1 battery-gauge SCL   -> REJECTED
//   GPIO21 -- DOCUMENTED as a modem-power candidate    -> REJECTED
//
// CHOSEN MAPPING (SDA/SCL/INT1) -- CONDITION: NO CAMERA IS USED.
// In the official Arduino-page camera table GPIO7, GPIO8 and GPIO9 are
// CAMERA-CONNECTOR lines. They are used here ONLY because this setup has NO
// camera module fitted and the "CAM" DIP switch is OFF: nothing else drives
// them, and the sensor test puts nothing but its own open-drain I2C / input
// function on them. A fitted camera WOULD drive them, so this mapping must move
// before a camera is ever attached.
//   SDA  = GPIO7  (camera-connector line)
//   SCL  = GPIO8  (camera-connector line)
//   INT1 = GPIO9  (camera-connector line)
//
// OPEN ITEM (not resolvable offline): the camera-connector pin table differs
// between V1 and V2, so the revision of THIS unit (the "V2.0" silkscreen on the
// back) must be confirmed by hand BEFORE wiring.
//
// PULL-UPS (NOT ASSERTED): whether the HW-614 module already carries the I2C
// pull-up resistors is NOT verified here, and this firmware makes NO claim that
// an external resistor is required (nor that it is not). The module's own wiring
// must be read from the HW-614 documentation and measured on the part in hand
// BEFORE any pull-up decision. The HW-614 SUPPLY (VS/3V3/5V) is NOT assumed
// either: this firmware only drives the open-drain I2C pins and reads INT1 as an
// input.
constexpr int      SENSOR_I2C_SDA_PIN    = 7;
constexpr int      SENSOR_I2C_SCL_PIN    = 8;
constexpr int      SENSOR_INT1_PIN       = 9;
constexpr uint32_t SENSOR_I2C_HZ         = 100000;  // conservative bus speed
constexpr uint32_t SENSOR_I2C_TIMEOUT_MS = 50;      // bounded Wire timeout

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
// SHORT NMEA window for the CGNSSINFO-vs-GGA/GSA DOP comparison (section 6h): a
// few seconds are enough for >= 1 GGA + 1 GSA at the module's 1 Hz output, and
// three such rounds stay well inside the bounded GNSS budget.
constexpr uint32_t GNSS_DOP_LISTEN_MS   = 6000;   // per DOP-comparison window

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

// --- Separate HTTPS diagnostic test (opt-in environment) -------------------
// A bounded GET to a FIXED public HTTPS web root, used ONLY by the dedicated
// `esp32-s3-a7670e-4g-httpstest` environment. It sends NO coordinates and NO
// device identifier (no query string at all); only the HTTP status code and the
// test stage are logged, never the URL.
//
// HTTPS is requested through the module's HTTP service by using an https:// URL.
// The EXACT A76XX HTTPS/SSL command (if any) and the certificate-verification
// configuration MUST be taken from the official A76XX AT manual and confirmed on
// the device; they are deliberately NOT hard-coded, because such commands differ
// between SIMCom families and must never be assumed.
constexpr const char* HTTPS_TEST_URL            = "https://motosiklet-takip.duckdns.org/";
constexpr uint32_t    HTTPS_TEST_URC_TIMEOUT_MS = 30000;  // max wait for +HTTPACTION

// --- Certificate-verified HTTPS test: TLS context 1 (opt-in environment) ----
// The default context 0 has authmode=0 (NO verification), no CA, SNI off and
// ignorelocaltime=1 -- the insecure defaults that produced +HTTPACTION 715.
// This test provisions a SEPARATE context (id 1) that VERIFIES the server:
//   * TLS1.2 only (sslversion = 3),
//   * authmode = 1 (server authentication; needs the root CA),
//   * enableSNI = 1,
//   * ignorelocaltime = 0 (the certificate validity is checked against the
//     modem clock, so a correct clock is required before the test),
//   * the real root CA of the server, downloaded to a NEW file name.
// The CA is the REAL trust anchor of motosiklet-takip.duckdns.org, verified by
// inspecting the live chain: ISRG Root X2 (NOT ISRG Root X1).
constexpr int         HTTPS_TEST_SSLCFG_ID            = 1;
constexpr const char* HTTPS_TEST_CA_FILE_NAME         = "isrgrootx2.pem"; // NEW file
constexpr uint32_t    HTTPS_TEST_PROMPT_TIMEOUT_MS    = 10000;   // wait for '>' prompt
constexpr uint32_t    HTTPS_TEST_CCERTDOWN_TIMEOUT_MS = 120000;  // documented A76XX max
// Trusted UTC is REQUIRED before the HTTPS test, but the firmware NEVER embeds a
// date. The UTC comes from the device GNSS (see gnss_time.*): the project's
// verified readiness flow is driven, then AT+CGPSINFO's UTC date/time is
// validated and converted to an epoch. Wi-Fi/NTP is NOT used and is NOT accepted
// as a verified time source. If no valid GNSS time is found within the bound, the
// test is NOT started.
constexpr uint32_t GNSS_TIME_MAX_WAIT_MS      = 120000;  // hard cap (<= 120 s)
constexpr uint32_t GNSS_TIME_POLL_INTERVAL_MS = 2000;    // between CGPSINFO polls

// --- RSA comparison target: TLS context 2 (opt-in environment) ---------------
// A SECOND, controlled target used ONLY for the comparison, so the ECDSA target
// above stays untouched. Its certificate chain is RSA, inspected live (2026-10-09):
//   leaf CN=valid-isrgrootx1.letsencrypt.org (RSA)
//     <- CN=YR1, O=Let's Encrypt
//     <- CN=Root YR, O=ISRG
//     <- CN=ISRG Root X1 (RSA root, self-signed)
// The CA is the REAL trust anchor ISRG Root X1, fetched from the OFFICIAL source
// (https://letsencrypt.org/certs/isrgrootx1.pem) and confirmed byte-identical to
// the live chain root. It is stored in a SEPARATE, NEW file so isrgrootx2.pem and
// TLS contexts 0/1 are NEVER touched. The SAME verification rules apply (TLS1.2,
// authmode=1, SNI=1, ignorelocaltime=0); certificate verification is NOT disabled
// and the ECDSA server/target is NOT changed.
//
// HONESTY: an RSA success here is NOT proof that ECDSA is unsupported; it only
// records whether the two controlled targets behave differently on this modem.
constexpr const char* HTTPS_TEST_RSA_URL         = "https://valid-isrgrootx1.letsencrypt.org/";
constexpr int         HTTPS_RSA_SSLCFG_ID        = 2;                  // a SEPARATE context
constexpr const char* HTTPS_RSA_CA_FILE_NAME     = "isrgrootx1.pem";   // NEW file (X1)

// --- First real position report to our Traccar server (opt-in tracktest env) -
// A SEPARATE, opt-in test that sends the FIRST real GNSS fix ONCE to our server
// using the RSA-verified TLS context 2 (ISRG Root X1) and the SAME bounded,
// desync-safe transport. It reuses the USB UTC feed and the verified GNSS
// readiness flow. The tracker is identified by the URL-safe uniqueId ONLY -- the
// IMEI is never read or sent. Rules enforced by posreport:
//   * a GET to the server WEB ROOT must first answer HTTP 200, else nothing sent;
//   * exactly ONE position request; the fix must be valid, non-default (not 0,0),
//     carry a valid UTC epoch and be FRESH relative to the trusted UTC;
//   * optional fields only when valid; the coordinate URL is never logged.
constexpr const char* TRACK_SERVER_ROOT_URL  = "https://motosiklet-takip.duckdns.org/";
constexpr const char* TRACK_INGEST_URL       = "https://motosiklet-takip.duckdns.org/ingest";
constexpr const char* TRACK_UNIQUE_ID        = "tuareg660-01";
constexpr int         TRACK_SSLCFG_ID        = 2;                 // RSA-verified ctx
constexpr const char* TRACK_CA_FILE_NAME     = "isrgrootx1.pem";  // ISRG Root X1
constexpr uint32_t    TRACK_GNSS_MAX_WAIT_MS = 600000;            // <= 10-minute cap
constexpr uint32_t    TRACK_MAX_FIX_AGE_SEC  = 900;               // vs trusted UTC

// Separate USERDATA diagnostic target -- BOUND to the VERIFIED server endpoint.
//
// The probe measures whether USERDATA survives a request, is overwritten by the
// next request, and whether it is still present AFTER HTTPTERM. The endpoint was
// VERIFIED ON THE SERVER (2026-10-18): exact path /probe, EXACT query
// run=<id>&step=<0..3>, no redirect, and it records ONLY the synthetic
// X-Moto-Probe header (count + order). It is NOT a real endpoint and carries no
// credential.
//
// Only SYNTHETIC `A-<runId>` / `B-<runId>` values are ever transmitted: no
// identifier, no token, no coordinate. RUN_ID must be NON-ZERO and UNIQUE PER RUN
// -- it is the only key that matches the device's four requests (R0/R1/R2/R3) to
// the server-side records. It must fit uint32 and match the server pattern
// ^[1-9][0-9]{0,9}$.
constexpr const char* USERDATA_PROBE_URL  = "https://motosiklet-takip.duckdns.org/probe";
constexpr const char* USERDATA_PROBE_HOST = "motosiklet-takip.duckdns.org";
// 2026-10-21 controlled run (FullSequence). For a NEW run pick a NEW value (e.g.
// date-derived); reusing one merges two runs in the server log and destroys the
// mapping. The BaselineOnly image uses its OWN id (2610210002).
constexpr uint32_t    USERDATA_PROBE_RUN_ID = 2610210001;

// Budget for the probe BOOT PREPARATION (trusted GNSS UTC -> verified TLS
// context 2 -> PDP). It is checked BETWEEN stages only: every blocking call
// keeps its own fixed timeout, so one long stage MAY overshoot this value.
// What it guarantees: once exceeded, NO new stage is entered, and the probe
// stops with an explicit reason having sent NEITHER USERDATA nor HTTPACTION.
constexpr uint32_t    USERDATA_PROBE_BUDGET_MS = 900000;

// WHICH probe sequence the diagnostic image runs (explicit, no implicit modes):
//   false = Full         : R0 -> R1(A) -> R2(B) -> HTTPTERM/INIT -> R3
//   true  = BaselineOnly : ONLY the headerless R0 request (step=0); it writes NO
//                          USERDATA header and never reaches R1/R2/R3.
// Switching this mode REQUIRES a NEW run id (a run id must never be reused:
// reusing one merges two runs in the server log and destroys the mapping).
constexpr bool        USERDATA_PROBE_BASELINE_ONLY = false;

// --- Health report TRANSPORT (P2) -- DEFAULT OFF and UNCONFIGURED ----------
// The health snapshot/query is ready, but no health endpoint exists or is
// verified. The transport therefore ships DISABLED with an EMPTY target: with
// either state it transmits NOT ONE AT byte. Fill URL/HOST/PORT only after the
// endpoint is verified, and do not invent a placeholder host.
constexpr bool        HEALTH_SEND_ENABLED   = false;
constexpr const char* HEALTH_URL            = "";
constexpr const char* HEALTH_HOST           = "";
constexpr int         HEALTH_PORT           = 443;  // exact match (no port = 443)
constexpr int         HEALTH_SSLCFG_ID      = 2;    // the verified TLS context
constexpr uint32_t    HEALTH_URC_TIMEOUT_MS = 30000;

// --- Continuous, computer-independent tracker (opt-in track-loop env) --------
// The `esp32-s3-a7670e-4g-track` environment runs `tracker::run()` FOREVER. It
// needs NO laptop: UTC and the fix come from the module's own GNSS engine, and
// the modem clock is set/verified from that UTC (never an embedded date, never a
// USB "TIME:<epoch>" feed). All waits below are BOUNDED. Only these settings are
// new; the endpoints / TLS context / CA file / uniqueId reuse the TRACK_* values
// above (ISRG Root X1, TLS context 2, TLS1.2 + authmode=1 + SNI=1 +
// ignorelocaltime=0).
//
//   * at most ONE fresh position every TRACK_LOOP_SEND_INTERVAL_SEC (60 s);
//   * a fix is FRESH only within +/-(TRACK_LOOP_MAX_FIX_AGE_SEC vs the CURRENT
//     running reference, with TRACK_LOOP_FUTURE_TOL_SEC of forward tolerance);
//   * each GNSS acquisition attempt is capped at TRACK_LOOP_GNSS_MAX_WAIT_MS; if
//     no fix arrives the loop waits TRACK_LOOP_FIX_RETRY_INTERVAL_MS and retries
//     (it does NOT stop permanently) while leaving the GNSS engine ON;
//   * after a network failure the retry interval grows from
//     TRACK_LOOP_BACKOFF_BASE_MS up to TRACK_LOOP_BACKOFF_CAP_MS;
//   * TRACK_LOOP_SLEEP_CAP_MS caps any single sleep.
// The startup web-root check runs ONCE (TRACK_LOOP_ROOT_CHECK_AT_STARTUP); the
// web root is NOT requested again before every send. GNSS recovery power-cycling
// is ENABLED for the FIRST preparation failure only: the tracker holds a budget
// of at most ONE controlled power-cycle for its whole lifetime (OFF is verified
// before ON is sent again, and no power command is sent on a desynced channel).
constexpr uint32_t TRACK_LOOP_SEND_INTERVAL_SEC     = 60;      // PARKED cadence
// The SEND cadence is SPLIT BY MODE: a parked device only needs a heartbeat, while
// a MOVING device is judged by its ROUTE RESOLUTION. TRACK_LOOP_MOVING_SEND_INTERVAL_SEC
// is the ROUTE TARGET (initial: 5 s). It is a TARGET, not a promise: the achieved
// cadence is MEASURED (sendGapMs/maxSendGapMs) and reported as met/not met.
constexpr uint32_t TRACK_LOOP_MOVING_SEND_INTERVAL_SEC = 5;
// PERIODIC STATUS: while the tracker RUNS, ONE compact, coordinate-free status line
// (active policy, quality counters, stack headroom, queue/send) is emitted this
// often. Without it the full status block prints ONLY when the loop stops, so a
// running device's policy/counters are invisible in the serial log.
constexpr uint32_t TRACK_LOOP_STATUS_INTERVAL_MS = 60000;  // <= 1 line / minute
// EVENT-LOG SPARSE SUMMARY: the PERSISTENT event log writes a coordinate-free
// summary only this often (NOT every status line). At the current event
// frequency this keeps the fixed 40-record ring covering HOURS, so an outage
// that happened hours ago can still be attributed after the fact.
constexpr uint32_t TRACK_LOOP_EVENTLOG_SUMMARY_INTERVAL_MS = 900000;  // 15 min
// A BACKLOG (more than TRACK_LOOP_BACKLOG_SEND_THRESHOLD records waiting) is
// drained with this SHORT interval instead of the park cadence, so a fast or
// recovered link is never throttled after an outage. The UART still carries ONE
// exchange at a time and a due sample is still taken before the send.
constexpr uint32_t TRACK_LOOP_BACKLOG_SEND_INTERVAL_SEC = 1;
constexpr uint8_t  TRACK_LOOP_BACKLOG_SEND_THRESHOLD    = 2;
// A send gap longer than the moving target + this slack counts as a MISSED
// route-resolution target (reported explicitly).
constexpr uint32_t TRACK_LOOP_ROUTE_TARGET_SLACK_MS     = 1000;
constexpr uint32_t TRACK_LOOP_MAX_FIX_AGE_SEC       = TRACK_MAX_FIX_AGE_SEC;
constexpr uint32_t TRACK_LOOP_FUTURE_TOL_SEC        = 30;      // small forward skew
constexpr uint32_t TRACK_LOOP_GNSS_MAX_WAIT_MS      = 600000;  // <= 10-min per attempt
constexpr uint32_t TRACK_LOOP_GNSS_POLL_MS          = 5000;    // between CGPSINFO polls
constexpr uint32_t TRACK_LOOP_FIX_RETRY_INTERVAL_MS = 30000;   // pause after "no fix"
constexpr uint32_t TRACK_LOOP_BACKOFF_BASE_MS       = 5000;    // first retry delay
constexpr uint32_t TRACK_LOOP_BACKOFF_CAP_MS        = 300000;  // backoff ceiling (<= 5 min)
constexpr uint32_t TRACK_LOOP_SLEEP_CAP_MS          = 300000;  // hard cap per sleep
constexpr bool     TRACK_LOOP_ROOT_CHECK_AT_STARTUP = true;    // once at startup only
constexpr bool     TRACK_LOOP_GNSS_ALLOW_RECOVERY   = true;    // ONE recovery per boot

// OPT-IN no-fix CROSS-CHECK (DIAGNOSTIC ONLY). While AT+CGPSINFO keeps answering
// "no fix", the tracker may ALSO ask the SEPARATE AT+CGNSSINFO command -- bounded
// and rate limited -- and print ONE coordinate-free comparison line (terminal
// result / fix state / satellite count / DOP). It NEVER feeds the position, the
// time, the quality gate or the send gate: nothing from this probe is ever used.
// Enabled for the controlled device test that must tell "+CGPSINFO no-fix" apart
// from "+CGNSSINFO sees a fix".
constexpr bool     TRACK_LOOP_GNSS_NOFIX_CGNSS_PROBE       = true;
constexpr uint32_t TRACK_LOOP_GNSS_NOFIX_CGNSS_INTERVAL_MS = 30000;  // between probes
constexpr uint8_t  TRACK_LOOP_GNSS_NOFIX_CGNSS_MAX         = 10;     // per bounded call

// EXPERIMENTAL quality policy (DEFAULT STRICT). When enabled, a FAIR measurement
// (HDOP/PDOP inside the FAIR bounds but outside GOOD) is ALSO accepted and LABELLED.
// FAIR never builds/moves the park anchor; it can START/CONFIRM movement only via the
// SEPARATE movement reference, under the existing movement rules. A label is NEVER a
// metre accuracy.
//
// It is enabled ONLY by an EXPLICIT build flag, so a STRICT image can never be
// confused with the experimental one: the `-track-fair` environment defines
// TRACK_EXPERIMENTAL_QUALITY=1; EVERY other build keeps the strict default (0).
#ifndef TRACK_EXPERIMENTAL_QUALITY
#define TRACK_EXPERIMENTAL_QUALITY 0
#endif
constexpr bool     TRACK_LOOP_ALLOW_FAIR_QUALITY   =
    (TRACK_EXPERIMENTAL_QUALITY != 0);
// Compile-time guard: the explicit flag MUST enable the policy, so a `-fair` image
// can never accidentally build in the STRICT state.
#if TRACK_EXPERIMENTAL_QUALITY
static_assert(TRACK_LOOP_ALLOW_FAIR_QUALITY,
              "TRACK_EXPERIMENTAL_QUALITY=1 must ENABLE the FAIR policy");
#endif
constexpr double   TRACK_LOOP_FAIR_MAX_HDOP        = 3.0;
constexpr double   TRACK_LOOP_FAIR_MAX_PDOP        = 6.0;

// Bounded AT recovery: a single GNSS poll/probe timeout (a common transient while
// the module is busy with the GNSS engine) must NOT become a permanent stop. The
// tracker may make at most TRACK_LOOP_GNSS_MAX_RESYNCS bounded "drain stale input
// + re-prove the link with a fixed AT" attempts; if the link cannot be re-verified
// the loop stops honestly (DESYNCED) and sends nothing further -- never a reset
// loop. Each recovery is bounded by TRACK_LOOP_GNSS_RESYNC_TIMEOUT_MS per attempt
// and at most TRACK_LOOP_GNSS_RESYNC_TRIES attempts. Recovery is NOT used for a
// genuinely ambiguous channel state; it only drains and re-verifies.
constexpr uint8_t  TRACK_LOOP_GNSS_MAX_RESYNCS      = 3;
constexpr uint32_t TRACK_LOOP_GNSS_RESYNC_TIMEOUT_MS = 2000;
constexpr uint8_t  TRACK_LOOP_GNSS_RESYNC_TRIES     = 3;

// --- Scheduler-level GNSS SLICING (fix for the proven starvation defect) -----
// MEASURED DEFECT: with the whole acquisition run inside ONE step(), a fix-less
// search (up to TRACK_LOOP_GNSS_MAX_WAIT_MS = 600 s) also blocked every DUE
// queued record for the same 600 s: the send section was reached only after a
// SUCCESSFUL fix, so a parked/indoor device sent nothing at all for hours.
// FIX: the same bounded attempt is executed as SHORT slices. Each step() stays
// inside the GNSS search for at most TRACK_LOOP_GNSS_SLICE_MS and then RETURNS to
// the scheduler, which can drain ONE due queue record (the record keeps its OWN
// GNSS time and is never re-stamped); between two slices of the SAME attempt the
// loop pauses TRACK_LOOP_GNSS_SLICE_PAUSE_MS. The TOTAL search stays bounded by
// the documented TRACK_LOOP_GNSS_MAX_WAIT_MS (the attempt cap is unchanged) and
// the GNSS engine is still left ON.
constexpr uint32_t TRACK_LOOP_GNSS_SLICE_MS       = 20000;  // per step()
constexpr uint32_t TRACK_LOOP_GNSS_SLICE_PAUSE_MS = 5000;   // between slices

// A queued record is only sent while it is still MEANINGFUL: older than this
// (measured against the CURRENT trusted UTC projected from the running reference)
// it is REFUSED, counted and its time range recorded. An outage therefore cannot
// become an unlimited stream of stale positions.
constexpr uint32_t TRACK_MAX_QUEUED_AGE_SEC = 21600;  // 6 h

// --- Bounded NETWORK recovery (SIM / registration / attach / PDP) -----------
// The four conditions are separated because each has a different remedy. Only
// STANDARD 3GPP commands are used (AT+CGATT=1 re-attach; AT+CGACT=1,<cid> on the
// EXISTING context/APN). The modem is NEVER reset on failure and the APN is NEVER
// written unless TRACK_APN is explicitly set below.
constexpr uint32_t TRACK_NET_ROUND_TIMEOUT_MS  = 30000;  // hard cap for ONE round
constexpr uint8_t  TRACK_NET_MAX_ATTACH_TRIES  = 2;      // AT+CGATT=1 attempts
constexpr uint8_t  TRACK_NET_MAX_ACTIVATE_TRIES = 2;     // AT+CGACT=1,<cid>
constexpr uint32_t TRACK_NET_ACTION_PAUSE_MS   = 3000;   // between action tries
// OPTIONAL APN, used ONLY to DEFINE a context when the modem has none AND this
// string is non-empty. Leave EMPTY (the default) so the firmware can never write
// an APN value: the device keeps the APN that was provisioned and verified on it,
// and a missing context is reported instead of being invented.
constexpr const char* TRACK_APN = "";

// --- Bounded DESYNC recovery for UNATTENDED tracking ------------------------
// A latched AT channel is drained and re-proven with the fixed "AT" handshake
// (never a blind command); at most this many bounded rounds are attempted,
// backoff apart. NO GPIO/power-cycle exists or is attempted: if the link cannot
// be re-verified the loop stops AND reports the blocker explicitly.
constexpr uint8_t  TRACK_DESYNC_RECOVERY_ROUNDS     = 3;
constexpr uint32_t TRACK_DESYNC_RECOVERY_BACKOFF_MS = 5000;

// --- Movement / stationary filtering (suppress GNSS drift) -------------------
// A stationary receiver jitters AND reports a noisy speed: measured on device, a
// parked unit produced 8-62 m position jumps and an intermittent speed >= 3 km/h.
// The GNSS speed ALONE must therefore NEVER move the anchor. The tracker pins a
// stationary receiver to a fixed ANCHOR (only the timestamp advances) and accepts
// a new position only when movement is proven:
//   * within TRACK_LOOP_ANCHOR_RADIUS_M -> stationary, whatever the speed;
//   * the first fix beyond the radius -> a MOVE-CANDIDATE (raw point not sent);
//   * movement is CONFIRMED by TWO consecutive samples that BOTH lie beyond the
//     radius, BOTH carry a valid GNSS speed >= TRACK_LOOP_GNSS_MOVE_SPEED_KMH,
//     whose step is >= TRACK_LOOP_PAIR_MIN_M and whose coordinate-derived speed
//     is >= TRACK_LOOP_COMPUTED_MOVE_MIN_KMH;
//   * three consecutive LOW-speed fixes beyond the radius clustered within
//     TRACK_LOOP_CLUSTER_MAX_M relocate the anchor to their MEDIAN
//     (RELOCATED-STATIONARY), so a device carried elsewhere and parked is not
//     rejected forever;
//   * MOVING mode continues while the coordinate-derived speed stays >=
//     TRACK_LOOP_COMPUTED_MOVE_MIN_KMH and exits after two calm cycles (derived
//     speed < TRACK_LOOP_MOVING_EXIT_KMH and step <= the radius).
// The altitude is NEVER movement evidence.
constexpr double   TRACK_LOOP_ANCHOR_RADIUS_M       = 35.0;  // <= this = stationary
constexpr double   TRACK_LOOP_GNSS_MOVE_SPEED_KMH   = 3.0;   // GNSS speed required
constexpr double   TRACK_LOOP_COMPUTED_MOVE_MIN_KMH = 2.0;   // derived speed to move
constexpr double   TRACK_LOOP_PAIR_MIN_M            = 15.0;  // min confirming step
constexpr double   TRACK_LOOP_CLUSTER_MAX_M         = 20.0;  // relocation cluster
constexpr double   TRACK_LOOP_MOVING_EXIT_KMH       = 1.5;   // derived speed (calm)

// --- Decoupled sampling cadence, short-displacement relocation, turns --------
// SAMPLING and the movement decision run on their OWN cadence, independent of
// TRACK_LOOP_SEND_INTERVAL_SEC (which only gates the HTTPS send). These are
// TARGETS only: the achieved intervals MUST be measured on the device (the
// firmware reports sampleGapMs / maxSampleGapMs); they are never assumed.
//
//   * a real SLOW carry that stays INSIDE the 35 m radius (for example the
//     motorcycle walked ~30 m to an office) is recognised from SEVERAL
//     time-ordered, mutually CONSISTENT quality samples displaced from the
//     anchor -- NOT by shrinking the radius. Park NOISE jitters around the
//     anchor and never forms such a cluster;
//   * a turn is an EXTRA point only when it is LONG and FAST enough
//     (step + speed + heading change): a slow, noisy bearing is never a turn.
constexpr uint32_t TRACK_LOOP_SAMPLE_INTERVAL_MS          = 2000;  // target while parked
constexpr uint32_t TRACK_LOOP_MOVING_SAMPLE_INTERVAL_MS   = 5000;  // target while moving
constexpr double   TRACK_LOOP_RELOCATE_MIN_M              = 25.0;  // displaced cluster (m)
constexpr double   TRACK_LOOP_RELOCATE_CLUSTER_M          = 20.0;  // cluster spread (m)
constexpr double   TRACK_LOOP_RELOCATE_BEARING_SPREAD_DEG = 60.0;  // bearing agreement
// A displaced cluster must ALSO be SUSTAINED for this many seconds of MEASURED
// GNSS time before it may relocate the anchor: a systematic multipath bias can
// pull a handful of CONSECUTIVE fixes ~25 m in one direction, and at the 2 s
// sampling cadence that would look exactly like a real ~30 m carry. A real
// carried displacement is held for far longer than a biased excursion.
constexpr double   TRACK_LOOP_RELOCATE_MIN_SPAN_SEC       = 20.0;  // sustained (s)
constexpr double   TRACK_LOOP_TURN_MIN_STEP_M             = 15.0;  // turn: min step (m)
constexpr double   TRACK_LOOP_TURN_MIN_SPEED_KMH          = 3.0;   // turn: min speed
constexpr double   TRACK_LOOP_TURN_MIN_BEARING_DELTA_DEG  = 30.0;  // turn: min heading Δ

// RECORD SELECTION / production control: a MEASUREMENT is not a RECORD. A route
// record is selected only when it carries new information (the first point, a real
// turn, a MOVING distance step of TRACK_LOOP_RECORD_MIN_DIST_M, or the steady
// interval) AND the production budget allows it. The budget is a token bucket
// refilled with ONE credit per TRACK_LOOP_RECORD_INTERVAL_MS and capped at
// TRACK_LOOP_RECORD_BURST credits; its interval is raised to the MEASURED longest
// send duration. Production therefore cannot exceed the send capacity (one record
// per send interval), so the queue does not grow without bound on a healthy link.
// A refused point is COUNTED (recordsDeferred), never silently dropped.
constexpr uint32_t TRACK_LOOP_RECORD_INTERVAL_MS        = 60000;  // PARKED: 1/min
constexpr uint32_t TRACK_LOOP_RECORD_INTERVAL_MOVING_MS = 5000;   // MOVING: target
constexpr uint8_t  TRACK_LOOP_RECORD_BURST       = 4;      // bounded burst above it
constexpr double   TRACK_LOOP_RECORD_MIN_DIST_M  = 50.0;   // MOVING distance step (m)
constexpr bool     TRACK_LOOP_RECORD_TURN_POINTS = true;   // a turn selects a record
// HIGH-WATER MARK: once the queue holds this many records (a backlog, e.g. during
// a network outage) record PRODUCTION PAUSES -- counted as deferred -- so the
// backlog is drained at the send capacity instead of overflowing the queue and
// overwriting the OLDEST route points. The queue therefore stays far below its
// 48-record capacity and the loss policy remains "refuse to produce".
constexpr uint8_t  TRACK_LOOP_RECORD_HIGH_WATER  = 8;
// SINGLE UART / SAMPLING PRIORITY: a long +HTTPACTION wait also blocks sampling.
// NO documented concurrent AT command exists, so no concurrency is assumed. The
// priority is applied at SCHEDULING level (a DUE SAMPLE is always taken before
// the send in the same cycle) and the send keeps the DOCUMENTED URC timeout
// (HTTPS_TEST_URC_TIMEOUT_MS). Shortening that wait is deliberately NOT done: an
// answer arriving after a shortened wait would leave stale input on the line and
// desynchronise the channel -- a WORSE failure than the gap. The residual gap is
// MEASURED (sampleGapMs / maxSampleGapMs) and reported, never declared absent.
// Send DURATIONS are measured too, so the record budget is lowered automatically
// if the achieved capacity is ever below one record per send interval.

// --- Initial ANCHOR estimation (see trackpolicy::AnchorThresholds) ----------
// The FIRST anchor is estimated from FIVE quality samples that belong to FIVE
// DISTINCT GNSS times -- a repeated timestamp is never counted twice -- instead
// of the median of three samples that could all come from one short window. The
// estimate is robust and weighted:
//   * the centre is the per-axis MEDIAN, so one wild fix cannot drag it;
//   * a sample further from that centre than BOTH TRACK_ANCHOR_OUTLIER_FLOOR_M
//     and TRACK_ANCHOR_MAD_K x (the median distance) is dropped as an outlier;
//   * at least TRACK_ANCHOR_MIN_KEPT consistent samples are required; otherwise
//     NO anchor is produced at all (an honest failure, never a guessed point);
//   * the anchor is the HDOP-WEIGHTED mean of the kept samples, computed in
//     local metres. The weights are bounded THREE times: every HDOP is clamped
//     to [TRACK_ANCHOR_HDOP_FLOOR, TRACK_ANCHOR_HDOP_CEIL], the shares are
//     normalised, and no single sample may carry more than
//     TRACK_ANCHOR_MAX_WEIGHT_FRACTION of the total weight.
// ONE window is bounded in TIME (TRACK_ANCHOR_WINDOW_MS) and in samples (the
// goal); a window that never becomes consistent is discarded and restarted, so
// the anchor can never be assembled from an endless dribble of samples.
//
// WHY THESE NUMBERS: the anchor only has to place a PARKED motorcycle well
// inside the 35 m stationary radius, so every threshold is TIED TO THAT RADIUS
// (the outlier floor is far below it, the spread cap a little above it) rather
// than to any claim about absolute accuracy. Averaging removes part of the
// RANDOM error only: a SYSTEMATIC error shared by every sample (a constant
// multipath bias, an antenna offset, a wrong datum) survives averaging intact.
constexpr uint8_t  TRACK_ANCHOR_SAMPLE_GOAL         = 5;      // distinct GNSS times
constexpr uint8_t  TRACK_ANCHOR_MIN_KEPT            = 3;      // consistent samples
constexpr double   TRACK_ANCHOR_OUTLIER_FLOOR_M     = 5.0;    // below: never outlier
constexpr double   TRACK_ANCHOR_MAD_K               = 3.0;    // d > K x median dist
constexpr double   TRACK_ANCHOR_MAX_SPREAD_M        = 60.0;   // kept-set sanity bound
constexpr double   TRACK_ANCHOR_HDOP_FLOOR          = 0.8;    // weight=1/clamp(hdop)^2
constexpr double   TRACK_ANCHOR_HDOP_CEIL           = 5.0;    // ... bounded weights
constexpr double   TRACK_ANCHOR_MAX_WEIGHT_FRACTION = 0.5;    // no sample dominates
constexpr uint32_t TRACK_ANCHOR_WINDOW_MS           = 900000; // <= 15 min per window

// --- Laptop-provided UTC over the USB console (bounded; no Wi-Fi/NTP) --------
// The firmware prints the token "TIME_REQUEST" on the USB console and waits a
// BOUNDED time for ONE message "TIME:<epoch>" from the operator's laptop (see
// scripts/send-utc-time.ps1). It reads ONLY the ESP32 USB console (Serial),
// never the modem UART, and NEVER turns console input into a free-form AT
// command: a validated epoch is used solely to set the modem clock (AT+CCLK).
// NO date is embedded, and the HTTPS test does NOT require GNSS readiness.
constexpr size_t   TIME_FEED_MAX_LINE = 32;     // bounded input line length
constexpr uint32_t TIME_FEED_WAIT_MS  = 10000;  // bounded wait per request
constexpr uint8_t  TIME_FEED_TRIES    = 3;      // bounded number of requests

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
