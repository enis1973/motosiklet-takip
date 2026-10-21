#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "at_client.h"
#include "event_log.h"
#include "gnss_time.h"
#include "health_schedule.h"
#include "health_send.h"
#include "net_recovery.h"
#include "track_policy.h"

// ---------------------------------------------------------------------------
// Continuous, computer-independent tracker (Arduino-free, host-testable).
//
// This is the core of the opt-in `esp32-s3-a7670e-4g-track` environment. It
// tracks WITHOUT a laptop: it takes its UTC and its position from the module's
// own GNSS engine (never from a USB "TIME:<epoch>" feed, never from an embedded
// date) and sends AT MOST ONE fresh position every 60 seconds to
// https://motosiklet-takip.duckdns.org/ingest over the EXISTING RSA-verified
// TLS context 2 (ISRG Root X1; TLS1.2, authmode=1, SNI=1, ignorelocaltime=0).
//
// Behaviour encoded here (each item is a review requirement):
//  1. No computer at boot: UTC comes from the verified GNSS readiness flow +
//     AT+CGPSINFO. The modem clock is set/verified from that UTC (tlsctx) and NO
//     HTTPS request is attempted until the clock/context is ready. No fixed date,
//     no disabled verification, no fake position.
//  2. Bounded GNSS acquisition: each acquisition attempt is capped (<= 10 min).
//     If no fix arrives, the loop does NOT give up permanently -- it waits a
//     controlled interval and retries. The GNSS engine is left ON (no needless
//     power-cycling): recovery is disabled by default.
//  3. At most one fresh position every 60 s. Freshness is judged against the
//     CURRENT reference (a running epoch projected from the last valid GNSS UTC
//     + elapsed millis), never against a single startup epoch; later fixes are
//     therefore accepted. A missing/stale/invalid fix sends nothing.
//  4. The working X1 CA / TLS context 2 flow is reused. A web-root check is done
//     ONCE at startup; it is NOT repeated before every send. Only valid optional
//     speed/bearing/altitude fields are appended (posreport).
//  5. On network loss: bounded timeouts and an increasing, CAPPED retry interval
//     (backoff). The APN/PDP settings are never changed. On an AT-channel desync
//     NO new command is sent; there is no verified reset command available, so
//     the loop stops cleanly and reports (no automatic reboot loop).
//  6. CA files are never deleted (tlsctx reuses an existing file). The coordinate
//     URL, raw GNSS answers, IMEI and secrets are never logged; only status, fix
//     age, HTTP result and a successful-send counter are surfaced. No actuator,
//     relay or remote AT console exists.
//  7. Hostname verification is NEVER declared proven without a negative test.
//
// step() performs ONE bounded cycle and returns; run() drives step() forever
// (until a desync stops it). Tests call step() directly with a scripted stream.
// ---------------------------------------------------------------------------

namespace tracker {

struct Config {
  // Endpoints / identity (the coordinate URL is built and sent, never logged).
  std::string rootUrl;      // server WEB ROOT (startup check only)
  std::string ingestUrl;    // the /ingest endpoint (no query string)
  std::string uniqueId;     // URL-safe tracker id (NEVER the IMEI)
  int sslCfgId = 2;         // the RSA-verified TLS context
  std::string caFileName = "isrgrootx1.pem";
  const char* caPem = nullptr;
  size_t caPemLen = 0;

  // Cadence / freshness (see trackpolicy::Cadence).
  trackpolicy::Cadence cadence;

  // Movement / stationary thresholds (see trackpolicy::MovementThresholds). The
  // GNSS speed field is NOT trusted on its own (a stationary receiver reports a
  // noisy speed), so a move needs TWO consistent samples plus a coordinate-
  // derived speed.
  double anchorRadiusM = 35.0;      // <= this distance from the anchor => fixed
  double gnssMoveSpeedKmh = 3.0;    // GNSS speed required for a movement sample
  double computedMoveMinKmh = 2.0;  // derived speed to confirm / keep moving
  double pairMinM = 15.0;           // min step between two confirming samples
  double clusterMaxM = 20.0;        // relocation cluster radius
  double movingExitKmh = 1.5;       // derived speed below this (calm) exits

  // Short-displacement relocation (a real SLOW carry INSIDE the radius): several
  // time-ordered, mutually consistent quality samples displaced from the anchor
  // relocate it. Park noise does not form such a cluster, so it never relocates.
  // The direction is the COORDINATE-DERIVED bearing (anchor -> sample), never the
  // GNSS course/bearing field, which is meaningless while (nearly) stationary.
  // A merely CONSISTENT cluster is not enough: it must also be SUSTAINED in the
  // samples' own MEASURED GNSS time (`relocateMinSpanSec`), because a systematic
  // multipath bias can pull several consecutive fixes ~25 m in ONE direction.
  double relocateMinM = 25.0;             // displaced-cluster distance (m)
  double relocateClusterM = 20.0;         // max mutual spread of the cluster (m)
  double relocateBearingSpreadDeg = 60.0; // max pairwise bearing disagreement
  double relocateMinSpanSec = 20.0;       // sustained displacement (s; 0 = none)

  // RECORD SELECTION / production control (sampling is NOT recording). A ROUTE
  // RECORD is produced only when it carries new information (first point, a real
  // turn, a MOVING distance step, or the mode's record interval) AND the send path
  // can still catch up. The budget is a token bucket refilled at that interval with
  // `recordBurstCredits` of allowance; its effective interval is raised to the
  // MEASURED longest send duration, so production can never exceed the capacity
  // that was actually achieved. The intervals are SPLIT BY MODE:
  uint32_t recordIntervalParkMs = 60000;   // PARKED: one record per minute
  uint32_t recordIntervalMovingMs = 5000;  // MOVING: the ROUTE TARGET resolution
  uint8_t  recordBurstCredits = 4;     // bounded burst above the steady rate
  double   recordMinDistanceM = 50.0;  // a MOVING point worth an early record
  bool     recordTurnPoints = true;    // a real turn forces an early record
  // A BACKLOG exists once the queue holds this many records: the send gate then
  // uses the SHORT backlog interval (Cadence::backlogSendIntervalSec) instead of
  // the park interval, so a fast link is never throttled after an outage.
  uint8_t  backlogSendThreshold = 2;
  // How much longer than the MOVING send target a gap may be before it is counted
  // as a MISSED route-resolution target (reported, never silently tolerated).
  uint32_t routeTargetSlackMs = 1000;
  // HIGH-WATER MARK: while the queue already holds this many records (a backlog),
  // record PRODUCTION PAUSES (counted as deferred) so the backlog can be drained
  // at the send capacity instead of overflowing the queue. The oldest records are
  // therefore never silently overwritten: the loss policy stays "refuse to
  // produce", and the queue stays far below its 48-record capacity.
  uint8_t  recordHighWaterMark = 8;
  // SINGLE UART: a long +HTTPACTION wait also BLOCKS sampling (no documented
  // concurrent AT command exists, so no concurrency is assumed). Sampling
  // PRIORITY is applied at scheduling level -- a due sample is always taken
  // before the send in the same cycle -- while the send keeps the DOCUMENTED URC
  // timeout (cfg.urcTimeoutMs). Shortening that wait is NOT done: a late answer
  // would leave stale input and desynchronise the channel. The residual sampling
  // gap is therefore MEASURED (sampleGapMs/maxSampleGapMs) and reported, never
  // declared absent.

  // Sampling cadence, DECOUPLED from the send gate. These are TARGETS only: the
  // actually achieved intervals depend on the modem and MUST be measured on the
  // device (see Status::sampleGapMs / Status::maxSampleGapMs) -- they are never
  // declared as achieved here.
  uint32_t sampleIntervalMs = 2000;        // target: keep the GNSS warm while still
  uint32_t movingSampleIntervalMs = 5000;  // target: a route point while moving

  // Turn recording: an EXTRA point on a real direction change. A slow/ noisy
  // bearing while (nearly) parked is never a turn (see trackpolicy::isTurn).
  double turnMinStepM = 15.0;
  double turnMinSpeedKmh = 3.0;
  double turnMinBearingDeltaDeg = 30.0;

  // Initial-anchor estimation (see trackpolicy::AnchorThresholds). The FIRST
  // anchor is an HDOP-weighted estimate over `anchor.sampleGoal` MATCHED quality
  // samples that belong to DISTINCT GNSS times; an inconsistent window produces
  // NO anchor at all (an honest failure instead of a guessed point).
  trackpolicy::AnchorThresholds anchor;

  // Bounded GNSS acquisition (each attempt is capped; the loop retries).
  uint32_t gnssMaxWaitMs = 600000;    // <= 10 min per acquisition attempt
  uint32_t gnssPollIntervalMs = 5000;
  uint32_t gnssReadyWaitMs = 15000;
  uint32_t gnssProbeTimeoutMs = 5000;
  uint8_t  gnssMaxProbeRounds = 3;
  bool     gnssAllowRecovery = false; // do NOT power-cycle GNSS needlessly

  // Bounded, safe recovery when a single GNSS poll/probe timeout latches the AT
  // channel out of sync (a common transient while the module is busy). At most
  // `gnssMaxResyncs` drain+re-handshake attempts are made; if the link cannot be
  // re-verified the loop stops honestly with desynced set (no reset loop). See
  // gnsstime::Plan for the exact semantics.
  uint8_t  gnssMaxResyncs = 3;
  uint32_t gnssResyncTimeoutMs = 2000;
  uint8_t  gnssResyncTries = 3;

  // OPT-IN no-fix CROSS-CHECK (DIAGNOSTIC ONLY). While AT+CGPSINFO keeps
  // answering "no fix", ask the SEPARATE AT+CGNSSINFO command (bounded + rate
  // limited) and print ONE coordinate-free comparison line (terminal result /
  // fix state / satellites / DOP). It changes NOTHING in the position, time,
  // quality-gate or send paths. See gnsstime::Plan for the exact semantics.
  bool     gnssNoFixCgnssProbe = false;
  uint32_t gnssNoFixCgnssProbeIntervalMs = 30000;
  uint8_t  gnssNoFixCgnssProbeMax = 10;

  // --- Bounded GNSS SLICING (scheduler level) -------------------------------
  // ONE acquisition attempt keeps its documented cap (gnssMaxWaitMs, <= 10 min),
  // but the attempt is now executed as a series of SHORT slices: each step()
  // spends at most gnssSliceMs inside the GNSS search and then RETURNS to the
  // scheduler. A fix-less search therefore can never block the send gate for the
  // whole attempt: a due queue record is sent between two slices while the
  // attempt itself continues across cycles (and restarts once its cap is spent).
  uint32_t gnssSliceMs = 20000;      // <= this much GNSS inside ONE step() call
  uint32_t gnssSlicePauseMs = 5000;  // pause between two slices of ONE attempt

  // A queued record is only sent while it is still MEANINGFUL: a position older
  // than this (measured against the CURRENT trusted UTC) is REFUSED and counted
  // (TrackQueue::aged), so an outage can never become an unlimited stream of
  // stale positions. 0 = no age limit (NOT recommended).
  uint32_t maxQueuedAgeSec = 21600;    // 6 h

  // --- Bounded NETWORK recovery (SIM / registration / attach / PDP) ---------
  // Enabled by default. It NEVER resets the modem and NEVER writes an APN value
  // (netPlan.apn stays empty unless a caller explicitly opts in), so the device
  // keeps the APN it was provisioned with and a failure is REPORTED instead.
  bool netRecoveryEnabled = true;
  netrecovery::Plan netPlan;

  // --- Bounded DESYNC recovery (for UNATTENDED tracking) --------------------
  // A latched AT channel is first DRAINED and re-proven with the fixed "AT"
  // handshake (AtClient::tryResync); at most desyncRecoveryRounds bounded rounds
  // are attempted, backoff apart. Blind commands are never sent on a latched
  // channel, and NO GPIO/power-cycle is available or attempted: if the link
  // cannot be re-verified the bounded burst is spent and the tracker enters a
  // COOLDOWN (see below); it never leaves the loop on a desync.
  uint8_t  desyncRecoveryRounds = 3;
  uint32_t desyncRecoveryBackoffMs = 5000;

  // A spent burst no longer ends the loop: the UART is left COMPLETELY SILENT for
  // a FIXED cooldown window and the SAME bounded recovery is retried afterwards.
  // The window is a flat, configurable value (no exponential growth), so the
  // attempt rate stays constant and predictable; the budget is renewed by the
  // WINDOW (time), never by an individual success.
  uint32_t desyncCooldownMs = 300000;      // fixed cooldown window: 5 minutes
  uint32_t desyncCooldownSliceMs = 5000;   // tick/console granularity while cooling

  // Bounded waits between cycles.
  uint32_t fixRetryIntervalMs = 30000;  // pause after "no fix" before retrying
  uint32_t backoffBaseMs = 5000;        // first retry delay after a failure
  uint32_t backoffCapMs = 300000;       // backoff ceiling (<= 5 min)
  uint32_t maxSleepMs = 300000;         // hard cap for any single sleep

  // HEALTH reporting (position-RECORD-INDEPENDENT): at most ONE health line per
  // this interval, so a long outage stays visible without flooding the log. A
  // health line NEVER creates a record or a send and never fabricates a position.
  uint32_t healthIntervalMs = 300000;   // <= one health line / 5 min

  // PERIODIC STATUS interval: while the tracker RUNS, step() emits ONE compact,
  // coordinate-free status stage this often, so the ACTIVE policy, the quality
  // counters and (on the device) the stack headroom stay OBSERVABLE in the loop --
  // the full status block otherwise prints only when run() returns (desync/stop).
  uint32_t statusIntervalMs = 60000;    // <= one status line / minute

  // PERSISTENT event-log SUMMARY interval (separate from the console status
  // line): a coordinate-free summary is written to the event log only this
  // often, so the fixed 40-record ring covers HOURS rather than minutes.
  uint32_t eventLogSummaryIntervalMs = 900000;  // 15 min

  // EXPERIMENTAL quality policy. When TRUE a FAIR measurement (inside the fair
  // HDOP/PDOP bounds but outside GOOD) is ALSO accepted. DEFAULT false = the strict
  // original behaviour. A FAIR sample NEVER builds/moves the sensitive park anchor
  // and NEVER drives the movement decision by itself (see tracker.cpp).
  bool   allowFairQuality = false;
  double fairQualityMaxHdop = 3.0;
  double fairQualityMaxPdop = 6.0;

  // OPTIONAL persistent EVENT LOG (see event_log.h). When NON-null the tracker
  // records coordinate-free transition/summary events (GNSS no-fix, quality
  // GOOD/FAIR/Rejected transitions, movement/anchor transitions, bounded stage
  // outcomes + durations, queue/send counters, desync/recovery). nullptr = NO
  // persistence (host tests / diagnostics), and the tracker's behaviour is
  // otherwise UNCHANGED. The pointer is non-const, so the const Config still
  // writes into the log.
  eventlog::Log* eventLog = nullptr;

  // OPTIONAL per-cycle tick, called at the TOP of every step() BEFORE any AT
  // traffic. The device uses it for the non-blocking console log-read command
  // (so reading the log needs neither the tracking loop to end nor a modem AT
  // command). It MUST return quickly and must never block on the modem.
  void (*onTick)(void* ctx) = nullptr;
  void* onTickCtx = nullptr;

  // ONE startup web-root check (never repeated per send).
  bool rootCheckAtStartup = true;

  // --- HEALTH REPORT integration (P3) ---------------------------------------
  // DEFAULT OFF. When false the whole health path is skipped: no extra AT
  // traffic, no clock read and no state change -- the existing tracking flow is
  // byte-identical. `healthPlan` ships EMPTY (and therefore NotConfigured) until
  // a verified endpoint and device authentication exist.
  bool healthReportEnabled = false;
  std::string healthFirmware;      // short build stamp for the snapshot
  healthsend::Plan healthPlan;     // endpoint/allowlist; empty by default
  // TEST SEAM ONLY. Production leaves this nullptr, so the health transport is
  // Blocked (secure device authentication is not implemented).
  healthsend::TransportFn healthTransport = nullptr;
  void* healthTransportCtx = nullptr;

  // Shared command timeouts / retries (bounded in AtClient).
  uint32_t commandTimeoutMs = 5000;
  uint32_t powerTimeoutMs = 15000;
  uint32_t urcTimeoutMs = 30000;
  uint32_t promptTimeoutMs = 10000;
  uint32_t certDownTimeoutMs = 120000;
  uint32_t handshakeTimeoutMs = 2000;
  uint8_t  handshakeTries = 5;
  uint8_t  retries = 1;
};

struct Status {
  bool active = false;          // the tracker is running (it never stops on "no fix")
  bool handshakeOk = false;     // the AT link answered
  bool contextVerified = false; // TLS context 2 provisioned + verified
  bool clockReady = false;      // a usable modem clock / trusted UTC was established
  bool rootChecked = false;     // the ONE startup web-root check ran
  bool rootOk = false;          // ...and it was HTTP 200
  bool desynced = false;        // AT channel lost sync -> loop stopped

  bool haveReference = false;   // a running UTC reference exists
  uint32_t refEpoch = 0;        // UTC epoch captured at refMs
  uint32_t refMs = 0;
  uint32_t lastFixEpoch = 0;    // epoch of the most recent ACCEPTED fix

  // Last PARSED measurement's quality/validity (coordinate-free). A rejected or
  // unmatched measurement updates these fields, but NEVER `lastFixEpoch`: the
  // accepted-fix time and the last-seen measurement are separate facts.
  bool   lastFixModeValid = false;
  int    lastFixMode = -1;
  bool   lastSatsValid = false;
  int    lastSats = -1;
  bool   lastHdopValid = false;
  double lastHdop = -1.0;
  bool   lastPdopValid = false;
  double lastPdop = -1.0;
  bool   lastQualityValid = false;
  int    lastQualityClass = -1;  // 0 Good, 1 Fair, 2 Rejected; -1 none

  uint32_t lastSendMs = 0;      // start of the most recent send ATTEMPT
  bool hasSent = false;
  uint32_t successCount = 0;    // positions the server accepted (HTTP 200 ONLY;
                                // a DB/map row is verified separately)
  uint32_t attemptCount = 0;    // send attempts
  uint32_t skipCount = 0;       // cycles skipped (not due / no fresh fix)
  uint8_t  consecutiveFailures = 0;
  uint8_t  readyFailures = 0;   // startup/provision/root retries (for backoff)
  int lastHttpStatus = -1;
  int lastRootStatus = -1;

  // Last GNSS acquisition DIAGNOSTICS (coordinate-free / raw-free). They make a
  // long wait explainable on the serial log: what dominated, how long a poll
  // took, how many bounded resyncs ran. NEVER a position and NEVER a raw answer.
  uint32_t gnssPolls = 0;
  uint32_t gnssNoFix = 0;
  uint32_t gnssMalformed = 0;
  uint32_t gnssMissing = 0;
  uint32_t gnssTimeouts = 0;
  uint32_t gnssErrors = 0;
  uint32_t gnssOverflows = 0;
  uint32_t gnssBusy = 0;
  uint32_t gnssInvalidUtc = 0;
  uint32_t gnssResyncs = 0;
  uint32_t gnssLastPollMs = 0;
  std::string gnssLastOutcome;
  // Readiness diagnostics (coordinate-free): explain a "not ready" outcome.
  std::string gnssReadiness;      // "ready (...)" / "NOT ready (...)"
  int gnssInitialPowerState = -1; // -1 unknown, 0 off, 1 on
  bool gnssPowerOnSent = false;   // AT+CGNSSPWR=1 transmitted
  int gnssPowerOnOutcome = -1;    // -1 none, 0 rejected, 1 accepted, 2 not-accepted
  bool gnssReadyUrc = false;      // "+CGNSSPWR: READY!" seen
  bool gnssProbeAnswered = false; // a readiness probe answered
  int gnssProbeCgps = -1;         // 0 rejected, 1 answered, 2 inconclusive, -1 none
  int gnssProbeCgnss = -1;        // same encoding, for AT+CGNSSINFO
  bool gnssRecoveryAvailable = true; // ONE power-cycle budget for the whole lifetime
  bool gnssRecoveryUsed = false;     // the ONE controlled power-cycle was spent
  bool gnssErrorStorm = false;    // the poll stopped early on repeated terminal ERRORs

  // --- HEALTH: position-RECORD-INDEPENDENT status --------------------------
  // One class per blocking layer, so no-fix / quality / anchor / network / TLS /
  // HTTP / desync are told APART. This NEVER creates a position, never a record
  // and never a send; it only states the current blocker (coordinate-free).
  std::string healthClass;   // IDLE/GNSS_NO_FIX/QUALITY_REJECTED/ANCHOR_PENDING/
                             // NETWORK/TLS/HTTP/AT_DESYNC/RECOVERY/OK
  std::string healthReason;  // short, coordinate-free explanation
  uint32_t healthEmits = 0;  // health lines actually emitted
  uint32_t lastHealthMs = 0; // monotonic time of the last health line
  bool lastHealthOk = false; // the last health class was OK

  // Movement-filter state + diagnostics. Only the decision text, distances (m)
  // and speeds (km/h) are safe to log; NO coordinate is stored here for logging.
  trackpolicy::MovementState movement;  // anchor / samples / cluster / moving
  trackpolicy::AnchorState anchor;      // initial-anchor estimator (matched samples)
  std::string lastMovementDecision;     // FIRST / STATIONARY-ANCHORED / ...
  // A MOVE-CANDIDATE (a recent sample beyond the radius) counts as "possibly
  // moving": the MOVING cadence and the MOVING record resolution then apply from
  // the FIRST candidate, so a route does not lose its beginning to the park
  // cadence while movement is still being confirmed.
  bool movementPending = false;
  double lastMovementDistanceM = 0.0;   // distance from the anchor (m)
  double lastMovementStepM = 0.0;       // step from the candidate/last (m)
  double lastMovementGnssKmh = -1.0;    // the reported GNSS speed (-1 = invalid)
  double lastMovementComputedKmh = -1.0;// coordinate-derived speed (-1 = n/a)
  uint32_t stationarySends = 0;         // cycles reported at the anchor
  uint32_t movingSends = 0;             // cycles that reported a new fix

  // Initial-anchor estimation DIAGNOSTICS (coordinate-free). They explain WHY an
  // anchor does or does not exist yet: how many distinct-time samples arrived,
  // how many were refused as repeats or as position/quality mismatches, how many
  // windows were discarded, and what quality/spread the anchor was built from.
  uint32_t anchorSamplesAccepted = 0;  // distinct-time quality samples received
  uint32_t anchorDuplicates = 0;       // re-read GNSS times refused
  uint32_t anchorUnmatched = 0;        // position+quality never paired -> refused
  uint32_t anchorDiscards = 0;         // inconsistent / expired windows discarded
  std::string lastAnchorOutcome;       // COLLECTING/ESTABLISHED/INSUFFICIENT/EXPIRED
  uint8_t  lastAnchorKept = 0;         // consistent samples behind the anchor
  uint8_t  lastAnchorOutliers = 0;     // samples dropped as outliers
  double   lastAnchorSpreadM = 0.0;    // max pairwise spread of the kept samples
  double   lastAnchorHdopMin = -1.0;   // HDOP of the kept samples (-1 = unknown)
  double   lastAnchorHdopMean = -1.0;
  double   lastAnchorHdopMax = -1.0;

  // ACCEPTED-measurement QUALITY counters (accumulated across cycles). They make the
  // ACTIVE policy's effect visible on a RUNNING device. Coordinate-free; a count is
  // never a position and never a metre accuracy.
  uint32_t goodSamples = 0;      // accepted measurements labelled GOOD
  uint32_t fairSamples = 0;      // accepted measurements labelled FAIR (experimental)
  uint32_t rejectedSamples = 0;  // fixes the quality gate REFUSED
  uint32_t lastStatusMs = 0;     // monotonic time of the last PERIODIC status line
  uint32_t lastLogSummaryMs = 0; // monotonic time of the last event-log summary

  // --- PERSISTENT EVENT-LOG transition tracking (coordinate-free) -------------
  // The log records STATE TRANSITIONS and coalesced summaries, never a line per
  // poll. These fields remember the LAST emitted state so a transition is emitted
  // exactly once (a repeated no-fix/rejected state is still re-emitted so the log
  // can COALESCE it into a summary with a repeat count).
  int    lastEventFixState = -2;  // -2 none, -1 no-fix, 0 Good, 1 Fair, 2 Rejected
  std::string lastEventMovement;  // last movement decision pushed to the log
  std::string lastEventAnchor;    // last anchor outcome pushed to the log

  // --- Sampling / recording metrics (coordinate-free) ------------------------
  bool     gnssReadyCached = false;    // the readiness flow was verified this boot
  bool     hasSampled = false;         // at least one sampling cycle has run
  uint32_t lastSampleMs = 0;           // monotonic time of the last sample
  uint32_t sampleGapMs = 0;            // most recently MEASURED sampling gap
  uint32_t maxSampleGapMs = 0;         // longest MEASURED sampling gap
  uint32_t samplesAccepted = 0;        // accepted samples (anchor feed)
  uint32_t routeRecords = 0;           // points pushed to the recording queue
  uint32_t turnRecords = 0;            // extra points recorded on a turn
  uint32_t anchorFilteredRecords = 0;  // records that are the park-filtered anchor
  uint32_t realGnssRecords = 0;        // records that are a REAL GNSS fix
  uint32_t movementConfirms = 0;       // MOVING-CONFIRMED transitions observed
  uint32_t lastMovementConfirmMs = 0;  // measured confirmation delay (0 = n/a)

  // --- Recording queue (RAM only; lost on power loss) ------------------------
  trackpolicy::TrackQueue queue;       // fixed-capacity ring (see track_policy.h)
  uint32_t queueDepth = 0;
  uint32_t queuePushed = 0;
  uint32_t queueDropped = 0;           // loss policy: the OLDEST record is dropped
  uint32_t queueSent = 0;
  uint32_t sendRetries = 0;            // sends retried after a failure
  uint32_t httpFailures = 0;           // non-2xx / unparsed HTTP results
  bool     lastSentWasFilteredAnchor = false;
  uint32_t movementStartMs = 0;        // when the current move-candidate run began

  // --- Record SELECTION / budget accounting (coordinate-free) ----------------
  trackpolicy::RecordBudget recordBudget;  // production control (token bucket)
  uint32_t lastBudgetMs = 0;           // last budget refill time (monotonic)
  bool     hasRecord = false;          // at least one route record exists
  uint32_t lastRecordMs = 0;           // monotonic time of the last SELECTED record
  // MEASUREMENT time of the last STORED record. A record may only be stored with a
  // STRICTLY NEWER measurement time: the same GNSS time is one point, and a
  // candidate held back during the movement-confirmation phase may already have
  // been stored as the park anchor -- it must never be stored (or sent) twice.
  uint32_t lastRecordEpoch = 0;
  double   lastRecordLat = 0.0;        // position of the last SELECTED record
  double   lastRecordLon = 0.0;
  uint32_t recordsSelected = 0;        // records produced (oldest-first in the queue)
  // ELIMINATED = an ELIGIBLE point that was NOT stored (budget spent / backlog
  // brake). It is a LOST record, not a deferred one: it says so in the name.
  uint32_t recordsEliminated = 0;
  uint32_t turnPointsEliminated = 0;   // ... of which real TURN points (visible!)
  uint32_t recordsDecimated = 0;       // samples not eligible (no new information)
  // Candidates the MOVEMENT policy itself threw away (a restarted run, a rejected
  // displaced window). They were never stored, so they are lost records too.
  uint32_t candidatesDiscarded = 0;
  // MEASURED route resolution: the interval between two SELECTED records.
  uint32_t recordGapMs = 0;
  uint32_t maxRecordGapMs = 0;
  uint32_t lastSendDurationMs = 0;     // MEASURED duration of the last send attempt
  uint32_t maxSendDurationMs = 0;      // MEASURED longest send attempt
  // MEASURED send cadence + the ROUTE TARGET verdict (moving only).
  uint32_t sendGapMs = 0;              // between two ACCEPTED sends
  uint32_t maxSendGapMs = 0;
  uint32_t routeTargetMisses = 0;      // accepted sends further apart than the target
  bool     routeTargetMet = false;     // the moving target was met (no misses)
  uint32_t lastEffectiveSendIntervalSec = 0;  // the gate actually used
  // A relocation is an INFERENCE from a clustered, direction-consistent
  // displacement -- NOT proof of motion (a sustained systematic bias looks the
  // same). It is reported as such and never sets moving mode.
  bool     lastRelocationInferred = false;
  // The PREVIOUS accepted sample (position + its OWN valid GNSS time) and whether
  // one exists: used ONLY to derive a local fallback movement speed.
  bool     hasPrevSample = false;
  double   prevSampleLat = 0.0;
  double   prevSampleLon = 0.0;
  uint32_t prevSampleEpoch = 0;
  // The last ACCEPTED send and whether one happened: used to MEASURE the achieved
  // route cadence and to report the target verdict honestly.
  bool     hasAcceptedSend = false;
  uint32_t lastAcceptedSendMs = 0;

  // Last accepted REAL fix + the last leg bearing, used ONLY for turn detection.
  bool     haveLastFixForTurn = false;
  double   lastFixLat = 0.0;
  double   lastFixLon = 0.0;
  uint32_t lastFixEpochForTurn = 0;
  bool     haveLastLeg = false;
  double   lastLegBearing = 0.0;

  // --- Bounded GNSS slicing / unattended-tracking accounting ----------------
  bool     gnssAttemptActive = false;  // ONE bounded attempt is in progress
  uint32_t gnssAttemptStartMs = 0;     // monotonic start of THAT attempt
  uint32_t gnssAttempts = 0;           // attempts started
  uint32_t gnssSlices = 0;             // slices executed (returned to scheduler)
  uint32_t lastGnssEpoch = 0;          // last ACCEPTED GNSS UTC (0 = never)
  // Queue hygiene: stale records REFUSED (see TrackQueue::aged).
  uint32_t queueAged = 0;

  // --- Bounded NETWORK recovery (coordinate-free result of the last round) --
  bool     netReady = false;           // the data link was verified ready
  uint32_t netRounds = 0;              // bounded rounds executed
  std::string lastNetOutcome;          // "READY" / "NO_PDP_DEFINED" / ...
  std::string lastNetReason;           // short; NEVER an APN value
  std::string lastNetStage;            // SIM / registration / attach / PDP
  bool     hasNetObservation = false;  // a real link check/transport result exists
  bool     lastNetObservedReady = false;
  bool     lastNetObservationKnown = false;  // the run gave a DEFINITIVE verdict
  uint32_t lastNetObservationMs = 0;   // monotonic observation time (0 is valid)

  // --- TLS observation (not merely a cached configuration flag) ------------
  bool     hasTlsObservation = false;  // provisioning/verification actually ran
  bool     lastTlsObservedVerified = false;
  bool     lastTlsObservationKnown = false;  // a COMPLETED verification is the
                                             // only definitive verdict
  uint32_t lastTlsObservationMs = 0;   // monotonic observation time (0 is valid)

  // --- Health-report transport accounting (separate from position) ---------
  uint32_t healthReportAttempts = 0;
  uint32_t healthReportSuccesses = 0;
  uint32_t healthReportFailures = 0;
  uint8_t  healthReportConsecutiveFailures = 0;
  bool     hasHealthReportAttempt = false;
  bool     hasHealthReportSuccess = false;
  uint32_t lastHealthReportAttemptMs = 0;
  uint32_t lastHealthReportSuccessMs = 0;
  int      lastHealthReportHttpStatus = -1;
  std::string healthReportState;       // pending/ok/fail/wait_utc/wait_tls/...

  // --- Bounded DESYNC recovery (unattended tracking) -----------------------
  uint8_t  desyncRecoveries = 0;       // bounded rounds already attempted
  bool     desyncRecoveryExhausted = false;  // all rounds failed: cooling down

  // --- DESYNC COOLDOWN (replaces the former terminal stop) ------------------
  // While a cooldown is active NOTHING is written to the UART (not even the fixed
  // "AT" probe); the console/onTick tick keeps running and the loop keeps the SAME
  // Status and the SAME position queue. The flag -- never a 0 sentinel -- says
  // whether a countdown is armed, so a clock that reads 0 (or wraps) is harmless.
  bool     desyncCooldownActive = false;
  uint32_t desyncCooldownStartMs = 0;   // start of the current cooldown window

  // --- EXPERIMENTAL authorized-HTTP blocker --------------------------------
  // An experimental USERDATA header was applied and its cleanup is NOT
  // documented/verified. Sending STOPS with an explicit reason (a terminal
  // blocker, NOT a network failure) and the queued records are preserved.
  bool     authBarrierTripped = false;

  // --- HEALTH scheduling state (P3; separate from the position counters) ----
  std::string healthChangeKey;     // last meaningful health signature
  uint32_t healthLastChangeMs = 0; // when that signature last changed
  bool     healthHasChange = false; // ...and only then is the time meaningful
  uint32_t healthDeferSinceMs = 0; // position-priority deferral start
  bool     healthHasDefer = false; // ...only when a deferral was started
  // Bounded retry gate for a BLOCKED/unprepared health path (no attempt was made,
  // so the scheduler's attempt-based backoff must not be charged).
  uint32_t healthBlockedUntilMs = 0;

  // --- Diagnostics that make an outage explainable (all coordinate-free) ----
  uint32_t lastHttpEpoch = 0;          // UTC of the last ACCEPTED send (0 = none)
  std::string lastErrorClass;          // "GNSS"/"NETWORK"/"HTTP"/"AT_DESYNC"/""

  std::string lastReason;
};

enum class Step {
  Sent,            // one position was sent and the server answered HTTP 200
                   // (transport acceptance ONLY; the map/DB record is separate)
  NotDue,          // the 60 s cadence gate is not satisfied yet
  FixUnavailable,  // no fix this cycle AND the bounded attempt was exhausted
  FixSearch,       // no fix in THIS SLICE; the attempt continues shortly (the
                   // scheduler keeps the send gate reachable in between)
  BackoffWait,     // a network failure occurred; back off before retrying
  NotReady,        // handshake/TLS/clock/root/network not ready; retry later
  Desynced,        // AT channel lost sync -> bounded recovery, else a cooldown
  DesyncCooldown,  // the bounded burst is spent: the UART stays SILENT until the
                   // (capped) cooldown expires, then the SAME bounded recovery is
                   // retried -- tick/console keep running, nothing is reset
  AuthBlocked,     // an experimental USERDATA header left an UNVERIFIED modem
                    // state: TERMINAL, STOP (no retry storm), queued records kept
};

using StageFn = void (*)(void* ctx, const char* stage);

// The bounded sleep run() takes AFTER step() returns Sent/NotDue. PURE (no I/O, no
// clock side effects) so the EXACT wait is host-testable. It is the MINIMUM of
// "milliseconds until the next send is allowed" and "milliseconds until the next
// sample is due", clipped to cfg.maxSleepMs. It must NEVER return the no-fix RETRY
// interval when work is ALREADY due: doing so silently throttled the MOVING/BACKLOG
// cadence to ~30 s per cycle (MEASURED on the device: ~35.8 s between sends).
uint32_t nextWakeMs(const Config& cfg, const Status& st, uint32_t nowMs);

// Runs ONE bounded cycle and returns what happened.
Step step(AtClient& at, at::NowFn now, at::DelayFn delay, const Config& cfg,
          Status& st, StageFn onStage = nullptr, void* ctx = nullptr);

// Drives step() forever with bounded, backoff-aware sleeps. A desync does NOT
// return: the burst is spent, the loop cools down (UART silent, tick alive) and
// then retries the same bounded recovery. It returns ONLY on a TERMINAL blocker
// (AuthBlocked) or an unreachable state -- never on "no fix", never on a desync.
void run(AtClient& at, at::NowFn now, at::DelayFn delay, const Config& cfg,
         Status& st, StageFn onStage = nullptr, void* ctx = nullptr);

const char* stepText(Step step);

}  // namespace tracker
