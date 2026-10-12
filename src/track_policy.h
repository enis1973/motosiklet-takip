#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// Pure, hardware-free scheduling/freshness/movement policy for tracking.
//
// The continuous tracker (src/tracker.*) must send AT MOST ONE fresh position
// every 60 seconds, must judge a fix's freshness against the CURRENT reference
// clock -- never against a single startup epoch -- and must NOT draw a fake line
// from the position jitter of a STATIONARY GNSS receiver. All of the arithmetic
// that decides this (and which is easy to get wrong) lives here so it can be
// exercised exhaustively on the host with `pio test -e native`:
//
//   * wraparound-safe elapsed time (millis() is a 32-bit counter that wraps);
//   * projecting the current UTC from a reference epoch without a wall clock;
//   * classifying a fix as fresh / stale / future / no-time / no-reference;
//   * the 60-second send gate;
//   * an increasing, CAPPED retry backoff (network failures);
//   * clipping a sleep to a hard cap (every wait stays bounded);
//   * a movement/stationary state machine that suppresses GNSS drift.
//
// Nothing here talks to the modem, reads a clock, allocates or logs.
// ---------------------------------------------------------------------------

namespace trackpolicy {

// Freshness of a fix relative to a current reference "now" (seconds).
enum class FixFreshness {
  Fresh,        // within [now - maxAgeSec, now + futureTolSec]
  Stale,        // older than now - maxAgeSec
  Future,       // more than futureTolSec ahead of now
  NoFixTime,    // the fix carries no valid UTC (fixEpoch == 0)
  NoReference,  // no trusted reference is available yet (nowEpoch == 0)
};

struct Cadence {
  uint32_t sendIntervalSec = 60;  // at most one send per this many seconds
  uint32_t maxFixAgeSec = 900;    // a fix older than this (vs NOW) is rejected
  uint32_t futureTolSec = 30;     // a small forward skew is tolerated
};

// Wraparound-safe elapsed milliseconds: `nowMs - sinceMs` in unsigned 32-bit
// arithmetic, so a millis() overflow between the two readings is correct.
uint32_t elapsedMs(uint32_t nowMs, uint32_t sinceMs);

// Project the current UTC (seconds) from a reference epoch captured at `baseMs`.
// Uses elapsedMs(), so it stays correct across a millis() overflow. Returns
// `baseEpoch` when baseEpoch == 0 (no reference).
uint32_t projectEpoch(uint32_t baseEpoch, uint32_t baseMs, uint32_t nowMs);

// Classify a fix epoch against the CURRENT reference nowEpoch.
FixFreshness classifyFix(uint32_t fixEpoch, uint32_t nowEpoch,
                         const Cadence& cadence);

// True only for FixFreshness::Fresh.
bool isFresh(FixFreshness f);

// The 60-second gate. When nothing has been sent yet it is always allowed;
// otherwise at least `sendIntervalSec` seconds must have elapsed since the last
// send (wraparound-safe). A zero interval means "always allowed".
bool sendAllowed(uint32_t nowMs, uint32_t lastSendMs, bool hasSent,
                 uint32_t sendIntervalSec);

// Milliseconds until the next send is allowed (0 when it is due now), clipped to
// `capMs` so the caller never sleeps unbounded.
uint32_t timeUntilNextSendMs(uint32_t nowMs, uint32_t lastSendMs, bool hasSent,
                             uint32_t sendIntervalSec, uint32_t capMs);

// Increasing, capped backoff: attempt 0 -> baseMs; every further attempt doubles
// the delay until it saturates at capMs. Never overflows.
uint32_t backoffMs(uint32_t baseMs, uint32_t capMs, uint8_t attempt);

// Clip a requested wait to a hard cap (capMs == 0 -> 0).
uint32_t clipWait(uint32_t wantMs, uint32_t capMs);

// ---------------------------------------------------------------------------
// Movement / stationary policy (GNSS drift suppression + relocation).
//
// A STATIONARY receiver jitters and reports a NOISY speed: measured on this
// device while it was physically still, position jumps of 8-62 m occurred and the
// reported speed field intermittently read >= 3 km/h. The GNSS speed ALONE must
// therefore NEVER move the anchor. The policy:
//
//   * the caller SEEDS the anchor (the estimator in this header) and a fix
//     within anchorRadiusM of that anchor is reported as STATIONARY-ANCHORED;
//   * a fix within anchorRadiusM of the anchor is STATIONARY-ANCHORED: the ANCHOR
//     is reported with the NEW timestamp, speed forced to 0, no bearing/altitude
//     (the map stays put while the data time advances) -- regardless of the
//     noisy speed field;
//   * the first fix beyond anchorRadiusM is a MOVE-CANDIDATE (raw point NOT sent);
//   * movement is CONFIRMED only by TWO consecutive samples that BOTH lie beyond
//     the radius, BOTH carry a valid GNSS speed >= gnssMoveSpeedKmh, whose step
//     is >= pairMinM, and whose COORDINATE-DERIVED speed (ordered timestamps) is
//     >= computedMoveMinKmh -> MOVING-CONFIRMED (enter moving mode). A low/invalid
//     speed candidate can NEVER be confirmed by a later high-speed fix; the later
//     fix only becomes a NEW candidate;
//   * a fix that returns inside the radius CANCELS a pending candidate;
//   * RELOCATED-STATIONARY: three consecutive LOW-speed fixes beyond the radius,
//     clustered within clusterMaxM of each other with valid ordered timestamps,
//     relocate the anchor to the MEDIAN of the three, so a device that is really
//     carried elsewhere and parked is NOT rejected forever;
//   * MOVING mode: while the coordinate-derived speed stays >= computedMoveMinKmh
//     the current positions are reported; TWO consecutive calm cycles (derived
//     speed < movingExitKmh AND step <= anchorRadiusM) return to stationary and
//     set the anchor to the last reliable position. The noisy GNSS speed can NOT
//     keep moving mode alive on its own;
//   * the altitude is NEVER movement evidence.
//
// Every decision, distance (m), GNSS speed and derived speed is safe to log; no
// coordinate is ever produced here.
// ---------------------------------------------------------------------------

// Great-circle (Haversine) distance in metres between two WGS-84 points.
double haversineMeters(double lat1Deg, double lon1Deg, double lat2Deg,
                       double lon2Deg);

struct MovementThresholds {
  double anchorRadiusM = 35.0;      // <= this distance from the anchor => fixed
  double gnssMoveSpeedKmh = 3.0;    // GNSS speed required for a movement sample
  double computedMoveMinKmh = 2.0;  // derived speed to confirm / keep moving
  double pairMinM = 15.0;           // min step between two confirming samples
  double clusterMaxM = 20.0;        // relocation cluster radius
  double movingExitKmh = 1.5;       // derived speed below this (calm) ...
};

enum class MovementDecision {
  First,                // no anchor yet -> adopt + report the real fix
  StationaryAnchored,   // within the radius -> report the ANCHOR (time advances)
  MoveCandidate,        // first outside fix -> pending; report the ANCHOR
  MovingConfirmed,      // two consistent samples -> adopt + report the fix
  RelocatedStationary,  // 3 clustered low-speed fixes -> new median anchor
  Moving,               // moving mode: report the current accepted position
};

const char* movementDecisionText(MovementDecision d);

struct MovementState {
  bool hasAnchor = false;
  double anchorLat = 0.0;
  double anchorLon = 0.0;

  // Up to THREE consecutive movement samples (each outside the anchor and with a
  // valid GNSS speed). MOVING-CONFIRMED requires three CONSISTENT ones.
  uint8_t moveCount = 0;
  double moveLat[3] = {0.0, 0.0, 0.0};
  double moveLon[3] = {0.0, 0.0, 0.0};
  uint32_t moveEpoch[3] = {0u, 0u, 0u};

  // Relocation cluster (up to three close low-speed outside fixes).
  uint8_t relocCount = 0;
  double relocLat[3] = {0.0, 0.0, 0.0};
  double relocLon[3] = {0.0, 0.0, 0.0};
  uint32_t relocEpoch[3] = {0u, 0u, 0u};

  // Moving mode.
  bool moving = false;
  double lastLat = 0.0;   // last accepted position (for the derived speed)
  double lastLon = 0.0;
  uint32_t lastEpoch = 0;
  uint8_t calmCount = 0;  // consecutive calm cycles while moving
};

// A single quality fix fed to the movement policy and the anchor builder.
struct MovementFix {
  double lat = 0.0;
  double lon = 0.0;
  bool speedValid = false;
  double speedKmh = 0.0;
  uint32_t epoch = 0;     // GNSS UTC epoch (0 = no valid time)
};

// ---------------------------------------------------------------------------
// Initial ANCHOR estimation from matched quality samples.
//
// The FIRST anchor must NEVER come from a single fix -- and not from one fix
// re-read either. It is estimated from `sampleGoal` quality samples that belong
// to DISTINCT GNSS times: the same timestamp is never counted twice, because a
// repeated measurement is not new evidence.
//
//   1. robust CENTRE = the per-axis MEDIAN of the retained samples;
//   2. OUTLIER rejection around that centre: a sample is dropped when its
//      distance from the centre exceeds BOTH `outlierFloorM` AND `madK` x (the
//      MEDIAN distance of all retained samples from the centre). A median-based
//      (MAD-style) rule is used because a mean/standard-deviation rule is
//      itself dragged outwards by the very outlier it is meant to remove;
//      `outlierFloorM` keeps the rule from firing on a healthy cluster whose
//      points are all sub-metre close, where the ratio is pure noise;
//   3. fewer than `minKept` samples left -> NO anchor at all. An inconsistent
//      window is DISCARDED and reported as such: a guessed point is never
//      produced;
//   4. otherwise the anchor is the HDOP-WEIGHTED MEAN of the kept samples,
//      computed in LOCAL METRIC coordinates (east/north metres around the
//      centre) so that the averaging is geometrically meaningful, and then
//      re-projected to degrees. The weights are bounded THREE times: every HDOP
//      is clamped to [hdopFloor, hdopCeil], the shares are normalised, and no
//      single sample may carry more than `maxWeightFraction` of the total
//      weight -- so one very good-looking fix can NOT dictate the anchor.
//
// AVERAGING IS NOT A GUARANTEE. Averaging independent, zero-mean noise shrinks
// it, but a SYSTEMATIC error common to every sample (a constant multipath bias,
// an antenna offset, a wrong datum) survives averaging untouched. A tight
// cluster is therefore evidence of STABILITY, not of absolute accuracy.
//
// ONE window is bounded in TIME (`windowMs`) as well as in samples, and a
// window that never becomes consistent is discarded and restarted, so the
// estimator can neither run forever nor keep a bad anchor.
// ---------------------------------------------------------------------------
constexpr uint8_t kMaxAnchorSamples = 10;  // hard cap on retained samples

// One MATCHED quality sample: the position and the quality come from the SAME
// modem answer (see parsers::CgnssInfo::coordinateValid).
struct AnchorSample {
  double lat = 0.0;
  double lon = 0.0;
  uint32_t epoch = 0;  // GNSS UTC of THIS sample (0 = no valid time)
  double hdop = 0.0;   // HDOP of THIS sample (<= 0 = not usable as a weight)
};

struct AnchorThresholds {
  uint8_t sampleGoal = 5;          // DISTINCT GNSS-time samples wanted
  uint8_t minKept = 3;             // consistent samples required for an anchor
  double outlierFloorM = 5.0;      // below this no sample is ever an outlier
  double madK = 3.0;               // outlier when d > madK * median distance
  double maxSpreadM = 60.0;        // hard sanity bound on the kept-set spread
  double hdopFloor = 0.8;          // weight = 1/clamp(hdop, floor, ceil)^2 ...
  double hdopCeil = 5.0;           // ... the clamp keeps every weight bounded
  double maxWeightFraction = 0.5;  // no single sample may exceed this share
  uint32_t windowMs = 900000;      // hard cap on ONE window (<= 15 min)
};

enum class AnchorOutcome {
  Collecting,       // still gathering distinct samples
  Established,      // the anchor exists (out coordinates filled)
  InsufficientSet,  // enough samples, too few consistent -> window DISCARDED
  WindowExpired,    // the window ran out of TIME -> window DISCARDED
};

struct AnchorEstimate {
  AnchorOutcome outcome = AnchorOutcome::Collecting;
  uint8_t acceptedSamples = 0;   // distinct-time samples in the CURRENT window
  uint8_t duplicateSamples = 0;  // re-reads of an already counted timestamp
  uint8_t untimedSamples = 0;    // samples with no GNSS time (never counted)
  uint8_t outlierSamples = 0;    // dropped by the outlier rule
  uint8_t keptSamples = 0;       // consistent samples behind the anchor
  double spreadM = 0.0;          // max pairwise distance of the KEPT samples
  double maxRadiusM = 0.0;       // max distance of a KEPT sample from the centre
  double rejectedM = -1.0;       // distance of the worst dropped outlier (-1 none)
  double hdopMin = -1.0;         // of the KEPT samples (-1 = not available)
  double hdopMax = -1.0;
  double hdopMean = -1.0;
  double anchorLat = 0.0;        // filled only when Established
  double anchorLon = 0.0;
};

struct AnchorState {
  AnchorSample sample[kMaxAnchorSamples];
  uint8_t count = 0;            // distinct-time samples in the current window
  uint8_t outliers = 0;         // dropped during the current window
  uint16_t duplicates = 0;      // re-read timestamps seen in the current window
  uint16_t untimed = 0;         // samples with no GNSS time in this window
  uint32_t windowStartMs = 0;   // start of the current window
  // An EXPLICIT activity flag rather than a `windowStartMs == 0` sentinel: a
  // caller whose monotonic clock legitimately reads 0 (very early after boot)
  // must still be able to start a window.
  bool windowActive = false;
  bool hasAnchor = false;
  double anchorLat = 0.0;
  double anchorLon = 0.0;
};

// Feed ONE matched quality sample. `nowMs` is the caller's monotonic clock and
// bounds ONE window in time. Returns the current estimate; when the outcome is
// Established the anchor is also written to `outAnchorLat`/`outAnchorLon` (and
// kept in `state`, so later samples return it immediately).
AnchorEstimate feedAnchorSample(const AnchorSample& sample, uint32_t nowMs,
                                const AnchorThresholds& th, AnchorState& state,
                                double& outAnchorLat, double& outAnchorLon);

struct MovementResult {
  MovementDecision decision = MovementDecision::StationaryAnchored;
  // Exactly one is true: report the fixed ANCHOR, or report the incoming fix.
  bool reportAnchor = false;
  bool reportFix = false;
  double distanceFromAnchorM = 0.0;  // distance to the anchor (m)
  double stepDistanceM = 0.0;        // step from the candidate/last accepted (m)
  double gnssSpeedKmh = -1.0;        // reported GNSS speed (-1 = invalid/absent)
  double computedSpeedKmh = -1.0;    // derived speed (-1 = not computable)
};

// Pure state machine. Updates `state` (anchor / candidate / cluster / moving) and
// returns which point the caller must report plus the decision diagnostics.
MovementResult evaluateMovement(const MovementFix& fix,
                                const MovementThresholds& th,
                                MovementState& state);

}  // namespace trackpolicy
