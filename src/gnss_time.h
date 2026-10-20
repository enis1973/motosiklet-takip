#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "at_client.h"
#include "track_policy.h"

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

// Hard cap on the samples ONE bounded acquisition can hand out. The anchor
// estimator keeps its own cap (trackpolicy::kMaxAnchorSamples); both are 10 so a
// single acquisition can always satisfy one whole estimator window.
constexpr uint8_t kMaxQualitySamples = 10;

// ONE quality sample whose POSITION and QUALITY come from the SAME
// AT+CGNSSINFO answer (never a position from one command paired with the quality
// of another). `epoch` is the GNSS UTC of this sample; a sample whose GNSS time
// could not be validated is never handed out, because samples from the same
// GNSS time may not be counted twice.
struct QualitySample {
  double latitude = 0.0;
  double longitude = 0.0;
  uint32_t epoch = 0;
  double hdop = 0.0;   // 0 = the answer carried no usable HDOP
  double pdop = 0.0;   // 0 = the answer carried no usable PDOP (carried END TO END)
  int fixMode = -1;    // 3 = 3D (documented encoding)
  int satsUsed = -1;
  bool timeFromCgnss = false;  // the UTC came from the SAME CGNSSINFO answer
  // The POLICY label of THIS sample (never a metre accuracy). Only Good may build/
  // move the sensitive park anchor; a Fair sample is an EXPERIMENTAL label.
  trackpolicy::QualityClass qualityClass = trackpolicy::QualityClass::Good;
};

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

  // INITIAL position-quality gate (official AT+CGNSSINFO, §24.2.12). A fix is
  // accepted only when it is a 3D fix with enough satellites and a good DOP; a
  // coordinate that fails the gate is NEVER handed to the caller (so it can never
  // build or move an anchor). Disable only for host tests of older behaviour.
  // When true the caller CERTIFIES that the GNSS engine was already verified
  // ready EARLIER in this boot, so the whole (bounded but long) readiness
  // sequence -- power query, power-on, READY wait, probes -- is SKIPPED and the
  // poll starts at once. The caller MUST clear this flag on any terminal ERROR,
  // power loss or restart (see Result::readinessInvalid), so a cold boot or a
  // real fault still runs the full flow. It changes NOTHING about the bounded
  // recovery / desync protections.
  bool   readinessVerified = false;

  bool   qualityGateEnabled = true;
  int    qualityMinFixMode = 3;     // 3 = 3D
  int    qualityMinSats = 6;        // total satellites used >= 6
  double qualityMaxHdop = 2.5;
  double qualityMaxPdop = 4.0;
  // EXPERIMENTAL FAIR tier. The STRICT default (qualityAllowFair=false) reproduces
  // the original single hard GOOD gate EXACTLY; the fair bounds are only consulted
  // when the caller explicitly opts in.
  bool   qualityAllowFair = false;
  double qualityFairMaxHdop = 3.0;
  double qualityFairMaxPdop = 6.0;

  // How many MATCHED quality samples ONE bounded acquisition should collect.
  // The DEFAULT (1) preserves the original single-fix behaviour used by the
  // one-shot tests. A caller that needs an anchor sets this to its sample goal
  // (5), and the acquisition keeps polling -- inside the SAME bounded window --
  // until it has that many DISTINCT GNSS times, the window expires, or the poll
  // cannot continue. The samples are always taken from the same AT+CGNSSINFO
  // answer as their quality, and a position that cannot be paired with its
  // quality is REJECTED (counted) instead of being guessed. A sample must ALSO
  // carry its OWN validated date/time: an answer whose date/time is MISSING or
  // INVALID is refused (counted) rather than paired with the time of another
  // command, so deduplication and the freshness check always run over the
  // verified time of ONE measurement.
  uint8_t  qualitySampleGoal = 1;
  uint8_t  maxQualitySamples = kMaxQualitySamples;  // hard array cap
  uint32_t sampleSpacingMs = 0;  // extra pause between two accepted samples

  // While the bounded search keeps waiting, emit ONE short, coordinate-free and
  // raw-free status line approximately this often (progress without a position
  // or any modem answer). Default ~30 s.
  uint32_t statusIntervalMs = 30000;

  // Bounded defence against a terminal-ERROR storm: when the GNSS engine is not
  // ready the modem rejects AT+CGPSINFO with a terminal ERROR on every attempt.
  // After this many CONSECUTIVE terminal ERRORs the bounded poll stops early so
  // the same command is NOT hammered for the whole (<=10 min) budget. A terminal
  // ERROR alone is NEVER treated as a lost-sync condition.
  uint8_t maxConsecutivePollErrors = 5;

  // OPT-IN coordinate capture. DEFAULT false keeps this module's privacy rule
  // (NO coordinate is ever copied out). Set true ONLY when the caller actually
  // needs the position (the track test); the coordinates are then copied into
  // Result::fix and are never logged by this module.
  bool captureFix = false;

  // OPT-IN no-fix CROSS-CHECK (DIAGNOSTIC ONLY). While AT+CGPSINFO keeps
  // answering "no fix", this asks the SEPARATE AT+CGNSSINFO command -- bounded
  // and rate limited -- and emits ONE coordinate-free comparison line per probe
  // (terminal result / fix state / satellites / DOP). It changes NOTHING in the
  // position, time, quality-gate or send paths: no coordinate, time or quality
  // from this probe is ever used. DEFAULT false (existing behaviour unchanged).
  bool     noFixCgnssProbe = false;
  uint32_t noFixCgnssProbeIntervalMs = 30000;  // >= this between two probes
  uint8_t  maxNoFixCgnssProbes = 10;           // hard cap per bounded call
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
  // MEASUREMENT quality carried with the point (measurement -> queue -> HTTP).
  // Set ONLY when the snapshot is a REAL measurement (not a park-anchor copy).
  // hdop/pdop are DOP values (dimensionless), NEVER a metre accuracy.
  bool qualityValid = false;
  double hdop = 0.0;      // 0 = unknown (never converted to a metre accuracy)
  double pdop = 0.0;      // 0 = unknown
  // -1 = unknown, else the integer value of trackpolicy::QualityClass
  // (0 = Good, 1 = Fair, 2 = Rejected).
  int qualityClass = -1;
};

// The LAST PARSED CGNSSINFO measurement's diagnostics (coordinate-free), carried
// so a later REJECTION can be explained. Every field keeps its OWN validity: a
// value is meaningful ONLY when its flag is true. Nothing here is a coordinate,
// a raw answer, a date/time string or a secret. `reason` is a STABLE code
// (trackpolicy::QualityReason). The measurement TIME is a SEPARATE concept: it is
// kept only when THIS answer validated its own UTC, never inferred otherwise.
struct MeasDiag {
  bool     attempted = false;   // the CGNSSINFO query actually ran
  uint8_t  parseStatus = 3;     // 0 layout recognised (mode+counts), 1 no-line,
                                // 2 layout NOT recognised, 3 n/a
  bool     fixModeValid = false; int fixMode = -1;
  bool     satsValid = false;    int sats = -1;
  bool     hdopValid = false;    double hdop = -1.0;
  bool     pdopValid = false;    double pdop = -1.0;
  // PER-FIELD DOP status, packed: high nibble PDOP / low nibble HDOP.
  // 0 = unknown, 1 = valid, 2 = empty, 3 = non-numeric, 4 = not > 0, 5 = > 50.
  // 0 (unknown) is the ONLY value an answer without a classified DOP produces.
  uint8_t  dopStatus = 0;
  uint8_t  reason = 0;          // trackpolicy::QualityReason code
  bool     measTimeValid = false;// THIS answer carried a VALIDATED UTC
  uint32_t measEpoch = 0;       // that UTC (meaningful only when measTimeValid)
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

  // Position QUALITY (coordinate-free, from AT+CGNSSINFO): the LAST fix evaluated.
  uint32_t qualityAcceptedCount = 0;  // fixes that passed the quality gate
  uint32_t qualityRejected = 0;       // fixes rejected by the quality gate
  uint32_t goodAcceptedCount = 0;     // accepted samples labelled GOOD
  uint32_t fairAcceptedCount = 0;     // accepted samples labelled FAIR (experimental)
  int lastFixMode = -1;               // 0/1 no fix, 2 = 2D, 3 = 3D
  int lastSats = -1;                  // total satellites used
  double lastPdop = -1.0;             // -1 = not recognised
  double lastHdop = -1.0;             // -1 = not recognised
  std::string lastQualityReason;      // short, coordinate-free reason
  MeasDiag lastMeas;                  // diagnostics of the LAST parsed measurement

  // --- MATCHED quality samples (opt-in: Plan::qualitySampleGoal > 1) --------
  // Each entry carries the position AND the quality AND the GNSS time of ONE
  // AT+CGNSSINFO answer. The list is bounded and never contains two samples from
  // the same GNSS time.
  QualitySample samples[kMaxQualitySamples];
  uint8_t sampleCount = 0;
  uint32_t duplicateTimeSkipped = 0;  // a sample whose GNSS time was already held
  uint32_t unmatchedRejected = 0;     // position/quality could not be paired
  double sampleHdopMin = -1.0;        // over the collected samples (-1 = none)
  double sampleHdopMax = -1.0;
  int lastSamplesWanted = 1;          // Plan::qualitySampleGoal for this run

  // Coordinate-free / raw-free acquisition DIAGNOSTICS (NEVER a position and
  // NEVER a raw modem answer). These make a long wait explainable on the serial
  // log: which outcome dominated, how long a poll took, how many resyncs ran.
  uint32_t pollTimeouts = 0;     // polls that timed out (and latched desync)
  uint32_t pollErrors = 0;       // polls that returned a terminal ERROR
  uint32_t pollOverflows = 0;    // polls whose answer overflowed a size limit
  uint32_t pollBusy = 0;         // polls refused because the line never went quiet
  uint32_t wellFormedNoFix = 0;  // well-formed but empty ("no fix yet")
  uint32_t malformedFixes = 0;   // a "+CGPSINFO:" line present but INVALID
  uint32_t missingLines = 0;     // no "+CGPSINFO:" line at all
  uint32_t invalidUtcFixes = 0;  // valid coordinate fix, INVALID UTC date/time
  uint32_t lastPollMs = 0;       // elapsed time of the most recent poll
  uint32_t statusReports = 0;    // periodic status lines emitted
  std::string lastPollOutcome;   // short text: fix / no-fix / malformed / timeout

  // Readiness DIAGNOSTICS (coordinate-free / raw-free): they explain WHY the
  // engine was or was not called ready, without any raw answer or position.
  int initialPowerState = -1;   // -1 unknown, 0 off, 1 on (first AT+CGNSSPWR?)
  bool powerOnSent = false;     // AT+CGNSSPWR=1 was actually transmitted
  int powerOnOutcome = -1;      // -1 none, 0 rejected, 1 accepted, 2 not-accepted
  bool readyUrcSeen = false;    // the "+CGNSSPWR: READY!" URC was seen
  bool probeAnswered = false;   // a readiness probe returned a well-formed answer
  int probeCgpsOutcome = -1;    // -1 none, 0 rejected, 1 answered, 2 inconclusive
  int probeCgnssOutcome = -1;   // ...for AT+CGNSSINFO (same encoding)
  bool recoveryUsed = false;    // the ONE controlled power-cycle actually ran
  // The engine stopped accepting position queries while the caller had certified
  // it ready (a terminal ERROR / ERROR storm during the poll): the caller MUST
  // treat the readiness cache as INVALID and run the full readiness flow again.
  bool readinessInvalid = false;
  std::string readinessText;    // short "ready (...)" / "NOT ready (...)" summary
  uint32_t maxErrorStreak = 0;  // longest run of CONSECUTIVE poll terminal ERRORs
  bool errorStorm = false;      // the poll stopped early on repeated ERRORs

  // --- OPT-IN no-fix CROSS-CHECK diagnostics (coordinate-free) --------------
  // Populated ONLY when Plan::noFixCgnssProbe is true. While AT+CGPSINFO keeps
  // answering "no fix", the SEPARATE AT+CGNSSINFO command is asked (bounded and
  // rate limited) so the log can tell "+CGPSINFO no-fix" apart from "+CGNSSINFO
  // sees a fix". This NEVER feeds the position/time paths: NO coordinate, NO
  // time and NO quality from this probe is ever used or handed to the caller.
  uint32_t noFixCgnssProbes = 0;     // AT+CGNSSINFO cross-check probes actually sent
  uint32_t noFixCgnssWithFix = 0;    // ...whose answer held a validated position
  int lastNoFixCgnssFixMode = -1;    // last probe's reported fix mode (-1 = none)
  int lastNoFixCgnssSats = -1;       // last probe's reported SV total (-1 = none)
  double lastNoFixCgnssPdop = -1.0;  // -1 = DOP not recognised
  double lastNoFixCgnssHdop = -1.0;  // -1 = DOP not recognised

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
