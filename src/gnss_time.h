#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "at_client.h"

// ---------------------------------------------------------------------------
// Trusted UTC from the device GNSS (Arduino-free, host-testable).
//
// The certificate-verified HTTPS test needs a CORRECT clock (context 1 uses
// ignorelocaltime=0). This module obtains UTC from the module's own GNSS engine
// and NEVER embeds a fixed date:
//   * it drives the project's EXISTING verified GNSS readiness flow
//     (parsers::GnssReadyFlow: power-state query -> power on -> bounded READY
//     wait -> bounded readiness probes -> optional single controlled recovery);
//   * it then polls AT+CGPSINFO and converts the documented UTC date (ddmmyy) and
//     time (hhmmss[.sss]) fields to a Unix epoch, validating a REAL calendar
//     date and rejecting implausible years (<2024 / >2069) and malformed values;
//   * the whole search is bounded by Plan::maxWaitMs (default/at most 120 s).
//
// PRIVACY: only the DATE and TIME are kept. The latitude/longitude are read by
// the parser but are NEVER copied out, logged or transmitted -- this module
// sends no position and no device identifier.
// ---------------------------------------------------------------------------

namespace gnsstime {

// Converts the +CGPSINFO UTC fields to a Unix epoch (seconds since 1970, UTC).
//   <date> = ddmmyy (6 digits), <time> = hhmmss[.sss].
// Returns false for a malformed field, an impossible calendar date (month/day/
// time out of range, no leap-year day) or an implausible year (outside 2024..2069).
// Pure: no clock is read or written and no default date is invented.
bool gnssUtcToEpoch(const std::string& date,
                    const std::string& time,
                    uint32_t& outEpoch);

struct Plan {
  uint32_t maxWaitMs = 120000;      // HARD cap for the WHOLE search (<= 120 s)
  uint32_t pollIntervalMs = 2000;   // pause between AT+CGPSINFO polls
  uint32_t readyWaitMs = 15000;     // max wait for the "+CGNSSPWR: READY!" URC
  uint32_t offConfirmWaitMs = 10000;// recovery: OFF-confirm window
  uint32_t probeTimeoutMs = 5000;   // per readiness-probe command
  uint8_t  maxProbeRounds = 3;      // readiness-probe round cap
  uint8_t  maxOffConfirmAttempts = 2;
  bool     allowRecovery = true;    // ONE controlled power-cycle, max
  uint32_t commandTimeoutMs = 5000; // ordinary queries
  uint32_t powerTimeoutMs = 15000;  // AT+CGNSSPWR=1
  uint8_t  retries = 1;             // ADDITIONAL attempts per plain command

  // Bounded, SAFE recovery after a lost-sync latch during GNSS acquisition.
  // A single AT+CGPSINFO poll timeout (a common, transient condition while the
  // module is busy with the GNSS engine) must NOT be treated as a permanent
  // desync. After such a latch the module may make at most `maxResyncs` attempts
  // to drain stale input and RE-PROVE the AT link ("AT" -> a CLEAN OK); each
  // attempt is bounded in time and bytes. If the link cannot be re-verified the
  // module stops honestly with desynced == true and transmits nothing further
  // (the AtClient latch blocks every later command). No reset loop is possible.
  uint8_t  maxResyncs = 3;          // hard cap on recovery attempts per run()
  uint32_t resyncTimeoutMs = 2000;  // per "AT" attempt inside one recovery
  uint8_t  resyncTries = 3;         // "AT" attempts per recovery (bounded)

  // OPT-IN coordinate capture. DEFAULT false keeps this module's privacy rule
  // (NO coordinate is ever copied out). Set true ONLY when the caller actually
  // needs the position (the track test); the coordinates are then copied into
  // Result::fix and are never logged by this module.
  bool captureFix = false;
};

// An opt-in snapshot of the FIRST validated fix. Coordinates are filled in ONLY
// when Plan::captureFix is true; otherwise `valid` stays false and the module
// keeps no coordinates at all. Optional measurements follow the same validity
// rule as parsers::GnssFix (a value is meaningful only when its flag is true).
struct FixSnapshot {
  bool valid = false;
  double latitude = 0.0;
  double longitude = 0.0;
  bool speedValid = false;
  double speedKmh = 0.0;      // converted from the documented knots (x 1.852)
  bool courseValid = false;
  double courseDeg = 0.0;
  bool altitudeValid = false;
  double altitudeM = 0.0;
};

struct Result {
  bool ran = false;
  bool handshakeOk = false;
  bool desynced = false;      // lost sync: nothing further is sent
  bool engineReady = false;   // the verified readiness flow concluded READY
  bool timeFound = false;     // a valid UTC date/time was obtained
  std::string utcDate;        // as reported by +CGPSINFO (ddmmyy) -- NOT a position
  std::string utcTime;        // as reported by +CGPSINFO (hhmmss[.sss])
  uint32_t epochUtc = 0;
  uint32_t waitedMs = 0;
  uint32_t polls = 0;
  uint32_t resyncs = 0;       // bounded AT re-verifications actually performed
  FixSnapshot fix;            // populated ONLY when Plan::captureFix is true
  std::string reason;
};

// Progress callback: one short stage name per step (URL-free, coordinate-free).
using StageFn = void (*)(void* ctx, const char* stage);

// Clock-injected (like AtClient) so the exact logic is host-testable.
void run(AtClient& at,
         at::NowFn now,
         at::DelayFn delay,
         const Plan& plan,
         Result& out,
         StageFn onStage = nullptr,
         void* ctx = nullptr);

}  // namespace gnsstime
