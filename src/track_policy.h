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
  // The SEND cadence is SPLIT BY MODE. A parked device only needs a heartbeat (its
  // position is the park anchor), while a MOVING device is judged by its ROUTE
  // RESOLUTION: the interval at which a real route point reaches the server.
  uint32_t sendIntervalSec = 60;       // PARKED: at most one send per interval
  uint32_t movingSendIntervalSec = 5;  // MOVING: the ROUTE TARGET (initial 5 s)
  // A BACKLOG (more than one record waiting) is drained WITHOUT the park interval:
  // the gap is bounded only by this short value, so a fast link is never throttled
  // by the slow parked cadence. The UART is still owned by one exchange at a time.
  uint32_t backlogSendIntervalSec = 1;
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

  // --- Short-displacement relocation (INSIDE the anchor radius) --------------
  // A real SLOW carry (for example the motorcycle being walked ~30 m to an
  // office) can sit entirely INSIDE the 35 m stationary radius, so the radius
  // test alone would suppress it forever. A short carry is instead recognised
  // from SEVERAL time-ordered, mutually CONSISTENT quality samples that form a
  // tight cluster displaced from the current anchor by at least `relocateMinM`
  // and in a CONSISTENT direction (bearing). Park NOISE is jitter AROUND the
  // anchor: it does not form a stable, consistently-directed cluster away from
  // it, so it never relocates. The radius is NOT reduced for this.
  // The direction test uses the COORDINATE-DERIVED bearing (anchor -> sample),
  // NEVER the GNSS course/bearing field: while (nearly) stationary the reported
  // heading is meaningless, so it is not accepted as movement evidence.
  // A cluster that is merely CONSISTENT is also NOT enough on its own: a
  // systematic multipath bias can pull several CONSECUTIVE fixes ~25 m in ONE
  // direction and would then look exactly like a carry. The displacement must
  // therefore also be SUSTAINED in the samples' own MEASURED GNSS time
  // (`relocateMinSpanSec`), which a short biased excursion is not.
  double relocateMinM = 25.0;       // displaced-cluster distance from the anchor
  double relocateClusterM = 20.0;   // max mutual spread of the displaced cluster
  double relocateBearingSpreadDeg = 60.0;  // max pairwise bearing disagreement
  // Minimum MEASURED GNSS-time span of a displaced cluster before it may
  // relocate the anchor. A real carried displacement is held for far longer than
  // a biased few-second excursion; 0 disables the requirement (three samples
  // then relocate immediately, i.e. the older behaviour).
  double relocateMinSpanSec = 20.0;  // sustained displacement (0 = no time floor)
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
  bool moveSpeedValid[3] = {false, false, false};
  double moveSpeedKmh[3] = {0.0, 0.0, 0.0};

  // Relocation cluster (up to three close low-speed fixes OUTSIDE the radius).
  uint8_t relocCount = 0;
  double relocLat[3] = {0.0, 0.0, 0.0};
  double relocLon[3] = {0.0, 0.0, 0.0};
  uint32_t relocEpoch[3] = {0u, 0u, 0u};
  bool relocSpeedValid[3] = {false, false, false};
  double relocSpeedKmh[3] = {0.0, 0.0, 0.0};

  // Short-displacement cluster (up to three INSIDE-radius samples that are
  // mutually consistent, time-ordered and displaced from the anchor).
  uint8_t dispCount = 0;
  double dispLat[3] = {0.0, 0.0, 0.0};
  double dispLon[3] = {0.0, 0.0, 0.0};
  uint32_t dispEpoch[3] = {0u, 0u, 0u};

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
  // Coordinate-DERIVED speed (km/h) between the PREVIOUS accepted sample and this
  // one, from their own VALID GNSS times (<= 0 = not computable). It is used as
  // the movement-speed evidence when the answer carried no usable <speed> field:
  // it is derived from the same measurement chain, never taken from another
  // command.
  double derivedSpeedKmh = 0.0;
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

  // ORDERED path of the samples behind a movement decision (route fidelity).
  // Filled ONLY for MovingConfirmed / RelocatedStationary: the earlier samples
  // that were held back while the decision was pending are handed out in
  // chronologically increasing epoch order, so a caller can record them instead
  // of losing the beginning of the route.
  uint8_t historyCount = 0;
  double historyLat[3] = {0.0, 0.0, 0.0};
  double historyLon[3] = {0.0, 0.0, 0.0};
  uint32_t historyEpoch[3] = {0u, 0u, 0u};
  bool historySpeedValid[3] = {false, false, false};
  double historySpeedKmh[3] = {0.0, 0.0, 0.0};

  // How many HELD samples this decision THREW AWAY: a candidate run restarted by
  // an inconsistent sample, a cluster that failed its consistency rule, or a
  // displaced window that was rejected. Those points are NOT recorded, so the
  // caller must count them as ELIMINATED records (never as "deferred"): the loss
  // is real and is reported.
  uint8_t discardedCount = 0;
};

// Great-circle bearing from point 1 to point 2, degrees in [0, 360).
double bearingDeg(double lat1Deg, double lon1Deg, double lat2Deg, double lon2Deg);

// Smallest absolute angular difference between two bearings, degrees in [0, 180].
double bearingDiffDeg(double aDeg, double bDeg);

// Pure state machine. Updates `state` (anchor / candidate / cluster / moving) and
// returns which point the caller must report plus the decision diagnostics.
MovementResult evaluateMovement(const MovementFix& fix,
                                const MovementThresholds& th,
                                MovementState& state);

// ---------------------------------------------------------------------------
// Bounded, fixed-capacity recording QUEUE (pure, allocation-free).
//
// A record keeps the MEASUREMENT TIME, the POSITION and the QUALITY of ONE
// accepted sample, plus whether it is the park-filtered ANCHOR or a REAL GNSS
// fix (so the two can be told apart in the counters/log without a coordinate).
// The queue is a fixed-size ring in RAM:
//   * it NEVER grows (no heap, no unbounded buffer);
//   * when it is FULL the OLDEST record is overwritten and `dropped` is
//     incremented -- the loss policy is explicit and countable, and the newest
//     measurements (the live route) are the ones kept;
//   * records are handed out in FIFO order (oldest first), so a route is sent
//     in the order it was driven.
// RAM ONLY: the whole queue is lost on a power cut. That limitation is REPORTED,
// never hidden behind a claim of durability.
//
// ACCOUNTING IDENTITY (holds at all times): pushed == popped + count + dropped.
// A dropped record is therefore never silent: it is counted AND its MEASUREMENT
// time is retained as a RANGE (firstDroppedEpoch..lastDroppedEpoch), so a route
// gap can be reported with the interval it covers, not just with a number.
// ---------------------------------------------------------------------------
constexpr uint8_t kTrackQueueCapacity = 48;

struct TrackPoint {
  double lat = 0.0;
  double lon = 0.0;
  uint32_t epoch = 0;            // the MEASUREMENT time (GNSS UTC, seconds)
  bool speedValid = false;
  double speedKmh = 0.0;
  bool courseValid = false;
  double courseDeg = 0.0;
  bool altitudeValid = false;
  double altitudeM = 0.0;
  bool filteredAnchor = false;   // true = park-filtered anchor, false = real fix
  // MEASUREMENT quality carried with the record (measurement -> queue -> HTTP).
  // Set ONLY for a REAL measurement; a park-anchor copy leaves it false. hdop/pdop
  // are DOP values (dimensionless), NEVER a metre accuracy.
  bool qualityValid = false;
  double hdop = 0.0;             // 0 = unknown
  double pdop = 0.0;             // 0 = unknown
  // -1 = unknown, else trackpolicy::QualityClass as int (0 = Good, 1 = Fair).
  int qualityClass = -1;
};

struct TrackQueue {
  TrackPoint items[kTrackQueueCapacity];
  uint8_t head = 0;              // index of the oldest record
  uint8_t count = 0;
  uint32_t pushed = 0;           // records ever pushed
  uint32_t dropped = 0;          // records lost to an overflow (oldest overwritten)
  uint32_t popped = 0;           // records ever removed by the sender
  // Records REFUSED for being too old (see queueDropAged). They are REMOVED from
  // the queue (so the accounting identity pushed == popped + count + dropped still
  // holds) and counted here, with the measurement-time RANGE they covered: a hole
  // in a route is reported with the interval it spans, never as a bare number.
  uint32_t aged = 0;             // records refused as STALE
  uint32_t firstAgedEpoch = 0;   // measurement time of the first aged record
  uint32_t lastAgedEpoch = 0;    // ... and of the last one
  // Time RANGE covered by the DROPPED records, taken from the overwritten points'
  // own GNSS times (0 = the dropped point carried no measurement time).
  uint32_t firstDroppedEpoch = 0;
  uint32_t lastDroppedEpoch = 0;
};

// Push one record. When the queue is full the OLDEST record is overwritten and
// `dropped` is incremented (the newest measurement is the one kept). Returns
// true when nothing was dropped, false when an overflow dropped the oldest.
bool queuePush(TrackQueue& q, const TrackPoint& p);

// Copy (without removing) the OLDEST record. False when the queue is empty.
bool queuePeek(const TrackQueue& q, TrackPoint& out);

// Remove and return the OLDEST record. False when the queue is empty.
bool queuePop(TrackQueue& q, TrackPoint& out);

// Refuse every record at the HEAD whose OWN measurement time is older than
// `maxAgeSec` relative to `nowEpoch` (a caller-provided CURRENT UTC projected
// from its trusted reference -- this function never reads a clock).
//
// WHY: a queue exists to survive an outage, but "survive" must not mean "send an
// arbitrarily old position as if it were current". The records are FIFO and their
// measurement times are monotonically increasing, so every stale record sits at
// the head; each one is POPPED (never silently overwritten), counted in `aged`
// and its time range recorded.
//
// The caller decides WHAT may be sent; a record with NO measurement time
// (epoch == 0) is NOT aged out here -- without a time there is no evidence that
// it is stale, so it keeps its place.
//
// Returns the number of records refused.
uint32_t queueDropAged(TrackQueue& q, uint32_t nowEpoch, uint32_t maxAgeSec);

// ---------------------------------------------------------------------------
// RECORDING BUDGET (production control).
//
// Sampling is NOT recording. A MEASUREMENT is taken at the sampling cadence (2 s
// parked / 5 s moving), but a ROUTE RECORD is only produced when it carries new
// information (the first point, a real turn, a MOVING distance step, or the
// steady interval) AND the send path can still catch up with it.
//
// The send gate emits at most ONE record per send interval (60 s), so the
// long-run record PRODUCTION must never exceed that: otherwise the fixed-size
// queue would fill silently and the OLDEST route points -- the ones that would
// have been sent first -- would be dropped continuously.
//
// This is a token bucket: one credit per `intervalMs` of MEASURED elapsed time, a
// bounded initial/burst allowance, and one credit consumed per recorded point.
// The caller chooses the interval as max(send interval, MEASURED longest send
// duration), so a slow link automatically lowers production to the capacity that
// was actually achieved. No heap, no clock: the caller supplies elapsed
// milliseconds (wraparound-safe), so this stays pure and host-testable.
// ---------------------------------------------------------------------------
struct RecordBudget {
  uint32_t intervalMs = 60000;  // one record per this interval (steady state)
  uint8_t  burstCredits = 4;    // bounded allowance above the steady rate
  uint8_t  credits = 0;         // credits currently available
  uint32_t carryMs = 0;         // refill remainder (never silently discarded)
  bool     started = false;     // the first call initialises the allowance
};

// Refill from elapsed MEASURED milliseconds: one credit per intervalMs, capped at
// burstCredits. `budgetElapsedMs` is the time since the previous refill call.
uint8_t refillRecordBudget(RecordBudget& budget, uint32_t budgetElapsedMs);

// Consume one credit for ONE record. False when the bucket is empty: the record
// must NOT be produced then (the caller counts and reports the deferral).
bool takeRecordCredit(RecordBudget& budget);

// ---------------------------------------------------------------------------
// Turn detection (a direction change is a route feature worth an extra point).
// A turn is ONLY recognised when the change is LONG enough and FAST enough to be
// a real direction change: a slow, noisy bearing while (nearly) parked is NEVER
// a turn. `bearingDeltaDeg` is the heading change between the two legs (see
// bearingDiffDeg), `stepM` the distance of the current leg and `speedKmh` its
// derived speed; a turn needs ALL THREE to clear their thresholds.
// ---------------------------------------------------------------------------
bool isTurn(double bearingDeltaDeg, double stepM, double speedKmh,
            double minStepM, double minSpeedKmh, double minBearingDeltaDeg);

// ---------------------------------------------------------------------------
// EXPERIMENTAL POSITION-QUALITY CLASSES (POLICY LABELS -- never accuracy in m)
// ---------------------------------------------------------------------------
// A quality LABEL for ONE measurement whose structure and OWN UTC are ALREADY
// valid (that is a PREREQUISITE handled elsewhere -- this never validates the
// quartet or the time). Thresholds are CONFIGURABLE; the DEFAULT reproduces the
// project's ORIGINAL strict gate:
//   * Good : hdop <= goodMaxHdop AND pdop <= goodMaxPdop AND fixMode >= minFixMode
//            AND sats >= minSats  (the ORIGINAL acceptance conditions);
//   * Fair : the GOOD test FAILED but hdop <= fairMaxHdop AND pdop <= fairMaxPdop
//            AND the same fixMode/sats conditions hold -> an EXPERIMENTAL tier;
//   * Rejected : anything else (never enters the experimental accept path).
// A label is a POLICY tag. It is NEVER a metre accuracy and NEVER a truth claim.
enum class QualityClass { Good, Fair, Rejected };

struct QualityThresholds {
  int    minFixMode = 3;      // 3 = 3D
  int    minSats = 6;
  double goodMaxHdop = 2.5;   // the ORIGINAL strict gate
  double goodMaxPdop = 4.0;
  double fairMaxHdop = 3.0;   // EXPERIMENTAL tier (only used by the opt-in path)
  double fairMaxPdop = 6.0;
  bool   allowFair = false;   // the STRICT policy is the DEFAULT
};

// FIXED, coordinate-free REJECTION-REASON code. These are STABLE on-flash values:
// a reader must never re-derive them from free text. `None` also covers an
// accepted (Good/Fair) or gate-disabled result.
enum class QualityReason : uint8_t {
  None = 0,        // accepted, or the gate was disabled
  Not3d = 1,       // a VALID fixMode < minFixMode (e.g. a measured 2D fix)
  FewSats = 2,     // reported satellites < minSats
  DopMissing = 3,  // the layout WAS recognised but HDOP/PDOP were missing
  HdopAbove = 4,   // HDOP above the accepted bounds (names WHICH bound failed)
  PdopAbove = 5,   // PDOP above the accepted bounds (HDOP within its bounds)
  NoLine = 6,      // the answer held no quality line at all
  ParseFailed = 7, // the quality layout could not be recognised
};

// Classify a VALIDATED measurement. A non-positive/non-finite DOP, a non-3D mode
// or too few satellites can NEVER be Good or Fair.
QualityClass classifyQuality(int fixMode, int sats, double hdop, double pdop,
                             const QualityThresholds& th);

// The SAME decision, but it ALSO reports the FIXED reason code for a rejection.
// This is the single source of truth: classifyQuality() delegates here so the
// label and the code can never disagree.
QualityClass classifyQualityWithReason(int fixMode, int sats, double hdop,
                                       double pdop, const QualityThresholds& th,
                                       QualityReason& reason);

// The SAME decision, from a measurement described by its PARSE VALIDITY as well
// as its fields, applying the requested PRIORITY: parse/field VALIDITY is
// evaluated BEFORE the thresholds. An UNKNOWN field is NEVER treated as a
// measured value, so an unrecognised fix mode is NEVER reported as a measured 2D
// fix:
//   * no quality line at all                        -> NoLine;
//   * a line whose layout is not recognised         -> ParseFailed;
//   * a RECOGNISED layout with a missing DOP trio   -> DopMissing;
//   * then, and ONLY then, the thresholds: a VALID fixMode < minFixMode -> Not3d,
//     too few satellites -> FewSats, HDOP/PDOP above the bounds ->
//     HdopAbove/PdopAbove.
// `countsParsed` is true when the mode + satellite counts were recognised (the
// layout was recognised); `dopParsed` is true when the DOP trio was too. The
// label/decision is IDENTICAL to classifyQualityWithReason for every case: all
// the parse-failure cases are Rejected, exactly as before.
QualityClass classifyMeasurementWithReason(bool present, bool countsParsed,
                                           bool dopParsed, int fixMode, int sats,
                                           double hdop, double pdop,
                                           const QualityThresholds& th,
                                           QualityReason& reason);

// The ACCEPT decision: strict accepts ONLY Good; the experimental policy may also
// accept Fair. Rejected is NEVER accepted.
bool qualityAccept(QualityClass cls, const QualityThresholds& th);

}  // namespace trackpolicy
