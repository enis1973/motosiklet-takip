#include "track_policy.h"

#include <cmath>

// ---------------------------------------------------------------------------
// Implementation notes (see the rules in track_policy.h). Everything here is a
// pure function of its arguments so it is fully host-testable.
// ---------------------------------------------------------------------------

namespace trackpolicy {

uint32_t elapsedMs(uint32_t nowMs, uint32_t sinceMs) {
  // Unsigned 32-bit subtraction: correct even when millis() wrapped between the
  // two readings (as long as the true gap is < 2^32 ms, i.e. < ~49.7 days).
  return nowMs - sinceMs;
}

uint32_t projectEpoch(uint32_t baseEpoch, uint32_t baseMs, uint32_t nowMs) {
  if (baseEpoch == 0) {
    return 0;  // no reference yet: never invent a time
  }
  return baseEpoch + elapsedMs(nowMs, baseMs) / 1000u;
}

FixFreshness classifyFix(uint32_t fixEpoch, uint32_t nowEpoch,
                         const Cadence& cadence) {
  if (fixEpoch == 0) {
    return FixFreshness::NoFixTime;
  }
  if (nowEpoch == 0) {
    return FixFreshness::NoReference;
  }
  if (fixEpoch > nowEpoch) {
    const uint32_t ahead = fixEpoch - nowEpoch;
    return (ahead > cadence.futureTolSec) ? FixFreshness::Future
                                          : FixFreshness::Fresh;
  }
  const uint32_t age = nowEpoch - fixEpoch;
  return (age > cadence.maxFixAgeSec) ? FixFreshness::Stale
                                      : FixFreshness::Fresh;
}

bool isFresh(FixFreshness f) { return f == FixFreshness::Fresh; }

bool sendAllowed(uint32_t nowMs, uint32_t lastSendMs, bool hasSent,
                 uint32_t sendIntervalSec) {
  if (!hasSent) {
    return true;
  }
  if (sendIntervalSec == 0) {
    return true;
  }
  const uint32_t intervalMs = sendIntervalSec * 1000u;
  return elapsedMs(nowMs, lastSendMs) >= intervalMs;
}

uint32_t timeUntilNextSendMs(uint32_t nowMs, uint32_t lastSendMs, bool hasSent,
                             uint32_t sendIntervalSec, uint32_t capMs) {
  if (!hasSent || sendIntervalSec == 0) {
    return 0;
  }
  const uint32_t intervalMs = sendIntervalSec * 1000u;
  const uint32_t elapsed = elapsedMs(nowMs, lastSendMs);
  if (elapsed >= intervalMs) {
    return 0;
  }
  return clipWait(intervalMs - elapsed, capMs);
}

uint32_t backoffMs(uint32_t baseMs, uint32_t capMs, uint8_t attempt) {
  if (baseMs == 0) {
    return 0;
  }
  uint32_t cap = capMs < baseMs ? baseMs : capMs;  // never below the base
  uint32_t result = baseMs;
  for (uint8_t i = 0; i < attempt; ++i) {
    if (result >= cap) {
      return cap;
    }
    // Double, but detect the overflow BEFORE it happens and clamp to the cap.
    if (result > cap / 2u) {
      return cap;
    }
    result *= 2u;
  }
  return result > cap ? cap : result;
}

uint32_t clipWait(uint32_t wantMs, uint32_t capMs) {
  return wantMs < capMs ? wantMs : capMs;
}

double haversineMeters(double lat1Deg, double lon1Deg, double lat2Deg,
                       double lon2Deg) {
  static const double kDegToRad = 3.14159265358979323846 / 180.0;
  static const double kEarthRadiusM = 6371000.0;  // mean Earth radius
  const double dLat = (lat2Deg - lat1Deg) * kDegToRad;
  const double dLon = (lon2Deg - lon1Deg) * kDegToRad;
  const double sLat = std::sin(dLat / 2.0);
  const double sLon = std::sin(dLon / 2.0);
  double a = sLat * sLat +
             std::cos(lat1Deg * kDegToRad) * std::cos(lat2Deg * kDegToRad) *
                 sLon * sLon;
  if (a < 0.0) {
    a = 0.0;
  }
  if (a > 1.0) {
    a = 1.0;
  }
  return 2.0 * kEarthRadiusM * std::asin(std::sqrt(a));
}

double bearingDeg(double lat1Deg, double lon1Deg, double lat2Deg, double lon2Deg) {
  static const double kDegToRad = 3.14159265358979323846 / 180.0;
  const double p1 = lat1Deg * kDegToRad;
  const double p2 = lat2Deg * kDegToRad;
  const double dl = (lon2Deg - lon1Deg) * kDegToRad;
  const double y = std::sin(dl) * std::cos(p2);
  const double x = std::cos(p1) * std::sin(p2) -
                   std::sin(p1) * std::cos(p2) * std::cos(dl);
  double b = std::atan2(y, x) / kDegToRad;
  if (b < 0.0) {
    b += 360.0;
  }
  return b;
}

double bearingDiffDeg(double aDeg, double bDeg) {
  double d = std::fabs(aDeg - bDeg);
  while (d > 360.0) {
    d -= 360.0;
  }
  if (d > 180.0) {
    d = 360.0 - d;
  }
  return d;
}

bool isTurn(double bearingDeltaDeg, double stepM, double speedKmh,
            double minStepM, double minSpeedKmh, double minBearingDeltaDeg) {
  if (stepM < minStepM) {
    return false;  // too short to be a real direction change
  }
  if (speedKmh < minSpeedKmh) {
    return false;  // slow / parked: a noisy bearing is NOT a turn
  }
  return bearingDeltaDeg >= minBearingDeltaDeg;
}

bool queuePush(TrackQueue& q, const TrackPoint& p) {
  ++q.pushed;
  if (q.count < kTrackQueueCapacity) {
    const uint8_t idx = static_cast<uint8_t>((q.head + q.count) % kTrackQueueCapacity);
    q.items[idx] = p;
    ++q.count;
    return true;
  }
  // FULL: overwrite the OLDEST record (the live route is what matters) and make
  // the loss explicit and countable: the count AND the MEASUREMENT-time range of
  // the dropped records are retained, so the gap can be reported as an interval.
  const uint32_t droppedEpoch = q.items[q.head].epoch;
  if (droppedEpoch != 0) {
    if (q.firstDroppedEpoch == 0) {
      q.firstDroppedEpoch = droppedEpoch;
    }
    q.lastDroppedEpoch = droppedEpoch;
  }
  q.items[q.head] = p;
  q.head = static_cast<uint8_t>((q.head + 1) % kTrackQueueCapacity);
  ++q.dropped;
  return false;
}

bool queuePeek(const TrackQueue& q, TrackPoint& out) {
  if (q.count == 0) {
    return false;
  }
  out = q.items[q.head];
  return true;
}

bool queuePop(TrackQueue& q, TrackPoint& out) {
  if (q.count == 0) {
    return false;
  }
  out = q.items[q.head];
  q.head = static_cast<uint8_t>((q.head + 1) % kTrackQueueCapacity);
  --q.count;
  ++q.popped;
  return true;
}

uint32_t queueDropAged(TrackQueue& q, uint32_t nowEpoch, uint32_t maxAgeSec) {
  uint32_t refused = 0;
  // Without a CURRENT trusted time nothing can be judged stale: refusing records
  // on a guess would silently delete a route.
  if (nowEpoch == 0) {
    return 0;
  }
  for (;;) {
    if (q.count == 0) {
      break;
    }
    const TrackPoint& headPoint = q.items[q.head];
    // A record with NO measurement time carries no evidence of being stale.
    if (headPoint.epoch == 0) {
      break;
    }
    // A record with a FUTURE time (a modem clock jump) is never aged out here:
    // "too old" must be measured, not assumed.
    if (headPoint.epoch > nowEpoch) {
      break;
    }
    if ((nowEpoch - headPoint.epoch) <= maxAgeSec) {
      break;  // FIFO + monotonic times: everything behind is younger as well
    }
    TrackPoint droppedPoint;
    if (!queuePop(q, droppedPoint)) {
      break;
    }
    ++q.aged;
    if (q.firstAgedEpoch == 0) {
      q.firstAgedEpoch = droppedPoint.epoch;
    }
    q.lastAgedEpoch = droppedPoint.epoch;
    ++refused;
  }
  return refused;
}

uint8_t refillRecordBudget(RecordBudget& budget, uint32_t budgetElapsedMs) {
  if (!budget.started) {
    budget.started = true;
    budget.credits = budget.burstCredits;
    budget.carryMs = 0;
    return budget.credits;
  }
  if (budget.credits > budget.burstCredits) {
    budget.credits = budget.burstCredits;  // never above the configured burst
  }
  if (budget.intervalMs == 0) {
    budget.credits = budget.burstCredits;  // unlimited: no production control
    budget.carryMs = 0;
    return budget.credits;
  }
  budget.carryMs += budgetElapsedMs;
  const uint32_t whole = budget.carryMs / budget.intervalMs;
  if (whole > 0) {
    budget.carryMs -= whole * budget.intervalMs;  // the remainder is KEPT
    const uint32_t room =
        budget.credits < budget.burstCredits
            ? static_cast<uint32_t>(budget.burstCredits - budget.credits)
            : 0u;
    const uint32_t add = whole > room ? room : whole;
    budget.credits = static_cast<uint8_t>(budget.credits + add);
  }
  return budget.credits;
}

bool takeRecordCredit(RecordBudget& budget) {
  if (budget.credits == 0) {
    return false;
  }
  --budget.credits;
  return true;
}

const char* movementDecisionText(MovementDecision d) {
  switch (d) {
    case MovementDecision::First:
      return "FIRST";
    case MovementDecision::StationaryAnchored:
      return "STATIONARY-ANCHORED";
    case MovementDecision::MoveCandidate:
      return "MOVE-CANDIDATE";
    case MovementDecision::MovingConfirmed:
      return "MOVING-CONFIRMED";
    case MovementDecision::RelocatedStationary:
      return "RELOCATED-STATIONARY";
    case MovementDecision::Moving:
      return "MOVING";
  }
  return "UNKNOWN";
}

namespace {

// Component-wise median of three values (the middle value).
double median3(double a, double b, double c) {
  if (a > b) {
    const double t = a;
    a = b;
    b = t;
  }
  if (b > c) {
    const double t = b;
    b = c;
    c = t;
  }
  if (a > b) {
    const double t = a;
    a = b;
    b = t;
  }
  return b;
}

// Coordinate+timestamp derived speed in km/h (m/s * 3.6), or -1 when it cannot
// be computed (missing or unsorted timestamps).
double derivedSpeedKmh(double lat1, double lon1, uint32_t epoch1, double lat2,
                       double lon2, uint32_t epoch2) {
  if (epoch1 == 0 || epoch2 == 0 || epoch2 <= epoch1) {
    return -1.0;
  }
  const double metres = haversineMeters(lat1, lon1, lat2, lon2);
  const double seconds = static_cast<double>(epoch2 - epoch1);
  return (metres / seconds) * 3.6;
}

// --- Small, allocation-free numeric helpers for the anchor estimator --------
// Insertion sort of a SHORT double array (never more than kMaxAnchorSamples
// entries), so the estimator needs no container and no heap.
void sortSmall(double* a, uint8_t n) {
  for (uint8_t i = 1; i < n; ++i) {
    const double key = a[i];
    uint8_t j = i;
    while (j > 0 && a[j - 1] > key) {
      a[j] = a[j - 1];
      --j;
    }
    a[j] = key;
  }
}

// Median of an ALREADY SORTED array (0.0 for an empty one).
double medianSorted(const double* a, uint8_t n) {
  if (n == 0) {
    return 0.0;
  }
  if ((n & 1u) != 0u) {
    return a[n / 2];
  }
  return 0.5 * (a[n / 2 - 1] + a[n / 2]);
}

// WGS-84 metres per degree of latitude used by the LOCAL tangent plane. This is
// the same constant the host tests use for their metre offsets, so the
// estimator, the tests and the movement thresholds all speak the same units.
constexpr double kMetresPerDegreeLat = 111320.0;
constexpr double kDegToRadLocal = 3.14159265358979323846 / 180.0;

// East/north offset in METRES of (latDeg, lonDeg) from the local origin
// (refLat, refLon). Only valid for the SMALL offsets the estimator ever sees
// (tens of metres), which is exactly the case here.
void localMetres(double latDeg, double lonDeg, double refLat, double refLon,
                 double& eastM, double& northM) {
  const double mPerDegLon = kMetresPerDegreeLat * std::cos(refLat * kDegToRadLocal);
  northM = (latDeg - refLat) * kMetresPerDegreeLat;
  eastM = (lonDeg - refLon) * mPerDegLon;
}

// Drop the CURRENT window so the next sample starts a fresh one. An anchor that
// is already established is NEVER discarded by this.
void resetAnchorWindow(AnchorState& st) {
  st.count = 0;
  st.outliers = 0;
  st.duplicates = 0;
  st.untimed = 0;
  st.windowStartMs = 0;
  st.windowActive = false;
}

// Saturing uint16 -> uint8 conversion for the reported counters.
uint8_t clampToU8(uint16_t v) { return v > 255u ? 255u : static_cast<uint8_t>(v); }

}  // namespace

MovementResult evaluateMovement(const MovementFix& fix,
                                const MovementThresholds& th,
                                MovementState& state) {
  MovementResult r;
  r.gnssSpeedKmh = fix.speedValid ? fix.speedKmh : -1.0;

  // The caller normally SEEDS the anchor (the estimator above: the HDOP-weighted
  // mean of >= 3 CONSISTENT, matched quality samples) before calling this.
  // Without an anchor the fix becomes a placeholder anchor.
  if (!state.hasAnchor) {
    state.hasAnchor = true;
    state.anchorLat = fix.lat;
    state.anchorLon = fix.lon;
    state.moveCount = 0;
    state.relocCount = 0;
    state.dispCount = 0;
    state.moving = false;
    state.calmCount = 0;
    state.lastLat = fix.lat;
    state.lastLon = fix.lon;
    state.lastEpoch = fix.epoch;
    r.decision = MovementDecision::First;
    r.reportFix = true;
    r.distanceFromAnchorM = 0.0;
    return r;
  }

  const double dist =
      haversineMeters(state.anchorLat, state.anchorLon, fix.lat, fix.lon);
  r.distanceFromAnchorM = dist;
  // Movement-SPEED evidence. A usable <speed> field from the SAME answer is
  // preferred; when the answer carried none, the COORDINATE-DERIVED speed of the
  // same measurement pair is used instead (nothing is taken from a different
  // command). Either way this is only "a plausible motion speed": confirmation
  // still requires consistent positions (a real step and a consistent derived
  // speed), so the noisy GNSS field alone can never move the anchor.
  const bool gnssSpeedOk = fix.speedValid && fix.speedKmh >= th.gnssMoveSpeedKmh;
  const bool derivedSpeedOk = fix.derivedSpeedKmh >= th.gnssMoveSpeedKmh;
  const bool fixSpeedOk = gnssSpeedOk || derivedSpeedOk;

  // --- MOVING mode (only the DERIVED speed keeps it alive) -----------------
  if (state.moving) {
    const double step =
        haversineMeters(state.lastLat, state.lastLon, fix.lat, fix.lon);
    const double derived =
        derivedSpeedKmh(state.lastLat, state.lastLon, state.lastEpoch, fix.lat,
                        fix.lon, fix.epoch);
    r.stepDistanceM = step;
    r.computedSpeedKmh = derived;

    if (derived >= th.computedMoveMinKmh) {
      state.lastLat = fix.lat;
      state.lastLon = fix.lon;
      state.lastEpoch = fix.epoch;
      state.anchorLat = fix.lat;
      state.anchorLon = fix.lon;
      state.calmCount = 0;
      r.decision = MovementDecision::Moving;
      r.reportFix = true;
      return r;
    }
    if (derived >= 0.0 && derived < th.movingExitKmh && step <= th.anchorRadiusM) {
      ++state.calmCount;
    } else {
      state.calmCount = 0;
    }
    if (state.calmCount >= 2) {
      state.moving = false;
      state.anchorLat = state.lastLat;
      state.anchorLon = state.lastLon;
      state.moveCount = 0;
      state.relocCount = 0;
      state.dispCount = 0;
      state.calmCount = 0;
      r.decision = MovementDecision::StationaryAnchored;
      r.reportAnchor = true;
      return r;
    }
    // While MOVING is CONFIRMED, a sample BEYOND the anchor radius can NEVER be
    // "still at the anchor": the device has displaced further than the radius. The
    // anchor therefore FOLLOWS it and the CURRENT position is reported. Reporting the
    // stale anchor here gave that OLD coordinate a NEW timestamp and FROZE the map
    // coordinate although the device had moved past the radius (MEASURED on the
    // device: an ~84 m step across a ~289 s fix gap was reported at the old anchor).
    // Only a WITHIN-radius sample may report the anchor, matching the documented
    // meaning of StationaryAnchored ("within the radius").
    if (step > th.anchorRadiusM) {
      state.lastLat = fix.lat;
      state.lastLon = fix.lon;
      state.lastEpoch = fix.epoch;
      state.anchorLat = fix.lat;
      state.anchorLon = fix.lon;
      state.moveCount = 0;
      state.relocCount = 0;
      state.dispCount = 0;
      state.calmCount = 0;
      r.decision = MovementDecision::Moving;
      r.reportFix = true;
      return r;
    }
    r.decision = MovementDecision::StationaryAnchored;
    r.reportAnchor = true;
    return r;
  }

  // --- STATIONARY / movement ----------------------------------------------
  if (dist <= th.anchorRadiusM) {
    // Within the radius is stationary REGARDLESS of the (noisy) GNSS speed --
    // UNLESS several time-ordered, mutually CONSISTENT samples form a tight
    // cluster displaced from the anchor: that is a real SHORT carry (a walk),
    // not park noise, and it must relocate the anchor instead of being hidden by
    // the radius. The radius itself is NOT reduced for this.
    // Coming back INSIDE the radius cancels a pending movement run: the held
    // candidates are ELIMINATED (they are not recorded), so they are counted.
    r.discardedCount = static_cast<uint8_t>(r.discardedCount + state.moveCount +
                                            state.relocCount);
    state.moveCount = 0;
    state.relocCount = 0;
    bool dispOk = (fix.epoch != 0) && dist >= th.relocateMinM;
    const double fixBearing =
        bearingDeg(state.anchorLat, state.anchorLon, fix.lat, fix.lon);
    if (dispOk) {
      for (uint8_t i = 0; i < state.dispCount && dispOk; ++i) {
        const double legBearing =
            bearingDeg(state.anchorLat, state.anchorLon, state.dispLat[i],
                       state.dispLon[i]);
        if (state.dispEpoch[i] == 0 || fix.epoch <= state.dispEpoch[i] ||
            haversineMeters(state.dispLat[i], state.dispLon[i], fix.lat,
                            fix.lon) > th.relocateClusterM ||
            bearingDiffDeg(legBearing, fixBearing) >
                th.relocateBearingSpreadDeg) {
          dispOk = false;
        }
      }
    }
    if (!dispOk) {
      // The displaced window did not stay consistent (or the fix came back closer
      // than relocateMinM): every sample held in it is ELIMINATED.
      r.discardedCount =
          static_cast<uint8_t>(r.discardedCount + state.dispCount);
      state.dispCount = 0;
      if (dist >= th.relocateMinM && fix.epoch != 0) {
        // A fresh displaced window starts with THIS sample.
        state.dispLat[0] = fix.lat;
        state.dispLon[0] = fix.lon;
        state.dispEpoch[0] = fix.epoch;
        state.dispCount = 1;
      }
    } else if (state.dispCount < 3) {
      state.dispLat[state.dispCount] = fix.lat;
      state.dispLon[state.dispCount] = fix.lon;
      state.dispEpoch[state.dispCount] = fix.epoch;
      ++state.dispCount;
    } else {
      // The window is FULL but has not been SUSTAINED long enough yet: keep slot
      // 0 (the OLDEST displaced sample, so the MEASURED span can still grow) and
      // roll the two newer slots. Without this, a fast sampling cadence (2 s)
      // would cap the span at a few seconds and a real carry could never prove
      // itself. Slot 0 stays bounded because the relocation fires as soon as the
      // span threshold is met.
      state.dispLat[1] = state.dispLat[2];
      state.dispLon[1] = state.dispLon[2];
      state.dispEpoch[1] = state.dispEpoch[2];
      state.dispLat[2] = fix.lat;
      state.dispLon[2] = fix.lon;
      state.dispEpoch[2] = fix.epoch;
    }
    // A CONSISTENT cluster is not yet a carry: it must also be SUSTAINED in the
    // samples' OWN GNSS time, so a systematic multipath bias that pulls a few
    // consecutive fixes ~25 m in one direction cannot relocate a parked anchor.
    // (relocateMinSpanSec == 0 keeps the older three-sample behaviour.)
    const double dispSpanSec =
        (state.dispCount >= 3 && fix.epoch >= state.dispEpoch[0])
            ? static_cast<double>(fix.epoch - state.dispEpoch[0])
            : 0.0;
    if (state.dispCount >= 3 && dispSpanSec >= th.relocateMinSpanSec) {
      const double centerLat =
          median3(state.dispLat[0], state.dispLat[1], state.dispLat[2]);
      const double centerLon =
          median3(state.dispLon[0], state.dispLon[1], state.dispLon[2]);
      for (uint8_t i = 0; i < 3; ++i) {  // ordered history for route fidelity
        r.historyLat[i] = state.dispLat[i];
        r.historyLon[i] = state.dispLon[i];
        r.historyEpoch[i] = state.dispEpoch[i];
        r.historySpeedValid[i] = false;
        r.historySpeedKmh[i] = 0.0;
      }
      r.historyCount = 3;
      state.anchorLat = centerLat;
      state.anchorLon = centerLon;
      state.lastLat = centerLat;
      state.lastLon = centerLon;
      state.lastEpoch = fix.epoch;
      state.dispCount = 0;
      r.decision = MovementDecision::RelocatedStationary;
      r.reportAnchor = true;
      return r;
    }
    r.decision = MovementDecision::StationaryAnchored;
    r.reportAnchor = true;
    return r;
  }
  // Beyond the radius: the OUTSIDE-cluster rule owns relocation.
  state.dispCount = 0;

  if (fixSpeedOk) {
    // Movement-sample run: THREE consistent samples are required (each step
    // >= pairMinM and derived >= computedMoveMinKmh). An inconsistent sample
    // restarts the run. GNSS speed alone can never confirm movement.
    if (state.moveCount > 0) {
      const uint8_t last = static_cast<uint8_t>(state.moveCount - 1);
      const double step = haversineMeters(state.moveLat[last], state.moveLon[last],
                                          fix.lat, fix.lon);
      const double derived = derivedSpeedKmh(
          state.moveLat[last], state.moveLon[last], state.moveEpoch[last], fix.lat,
          fix.lon, fix.epoch);
      r.stepDistanceM = step;
      r.computedSpeedKmh = derived;
      if (!(derived >= 0.0 && step >= th.pairMinM &&
            derived >= th.computedMoveMinKmh)) {
        // Inconsistent: the run restarts and the samples held in it are
        // ELIMINATED (they are not recorded), so they are counted.
        r.discardedCount =
            static_cast<uint8_t>(r.discardedCount + state.moveCount);
        state.moveCount = 0;
      }
    }
    if (state.moveCount < 3) {
      state.moveLat[state.moveCount] = fix.lat;
      state.moveLon[state.moveCount] = fix.lon;
      state.moveEpoch[state.moveCount] = fix.epoch;
      state.moveSpeedValid[state.moveCount] = fix.speedValid;
      state.moveSpeedKmh[state.moveCount] = fix.speedKmh;
      ++state.moveCount;
    }
    state.relocCount = 0;  // a high-speed fix is not part of a low-speed cluster
    if (state.moveCount >= 3) {
      for (uint8_t i = 0; i < 3; ++i) {  // ordered history for route fidelity
        r.historyLat[i] = state.moveLat[i];
        r.historyLon[i] = state.moveLon[i];
        r.historyEpoch[i] = state.moveEpoch[i];
        r.historySpeedValid[i] = state.moveSpeedValid[i];
        r.historySpeedKmh[i] = state.moveSpeedKmh[i];
      }
      r.historyCount = 3;
      state.moving = true;
      state.calmCount = 0;
      state.lastLat = fix.lat;
      state.lastLon = fix.lon;
      state.lastEpoch = fix.epoch;
      state.anchorLat = fix.lat;
      state.anchorLon = fix.lon;
      state.moveCount = 0;
      r.decision = MovementDecision::MovingConfirmed;
      r.reportFix = true;
      return r;
    }
    r.decision = MovementDecision::MoveCandidate;
    r.reportAnchor = true;
    return r;
  }

  // Low/invalid-speed sample beyond the radius: only the relocation cluster. The
  // pending movement run is ELIMINATED here (its samples are not recorded).
  r.discardedCount = static_cast<uint8_t>(r.discardedCount + state.moveCount);
  state.moveCount = 0;
  bool clusterOk = (fix.epoch != 0);
  for (uint8_t i = 0; i < state.relocCount && clusterOk; ++i) {
    if (state.relocEpoch[i] == 0 || fix.epoch <= state.relocEpoch[i] ||
        haversineMeters(state.relocLat[i], state.relocLon[i], fix.lat, fix.lon) >
            th.clusterMaxM) {
      clusterOk = false;
    }
  }
  if (!clusterOk) {
    // The cluster broke: the samples held in it are ELIMINATED (not recorded).
    r.discardedCount = static_cast<uint8_t>(r.discardedCount + state.relocCount);
    state.relocCount = 0;
  }
  if (state.relocCount < 3) {
    state.relocLat[state.relocCount] = fix.lat;
    state.relocLon[state.relocCount] = fix.lon;
    state.relocEpoch[state.relocCount] = fix.epoch;
    state.relocSpeedValid[state.relocCount] = fix.speedValid;
    state.relocSpeedKmh[state.relocCount] = fix.speedKmh;
    ++state.relocCount;
  } else {
    // Same rule as the INSIDE-radius cluster: keep the OLDEST sample of the
    // cluster so the measured span can grow at any sampling cadence, and roll
    // the two newer slots.
    state.relocLat[1] = state.relocLat[2];
    state.relocLon[1] = state.relocLon[2];
    state.relocEpoch[1] = state.relocEpoch[2];
    state.relocSpeedValid[1] = state.relocSpeedValid[2];
    state.relocSpeedKmh[1] = state.relocSpeedKmh[2];
    state.relocLat[2] = fix.lat;
    state.relocLon[2] = fix.lon;
    state.relocEpoch[2] = fix.epoch;
    state.relocSpeedValid[2] = fix.speedValid;
    state.relocSpeedKmh[2] = fix.speedKmh;
  }
  // A low-speed cluster must be SUSTAINED in GNSS time before it may relocate:
  // consecutive biased fixes beyond the radius are not a carried displacement.
  const double relocSpanSec =
      (state.relocCount >= 3 && fix.epoch >= state.relocEpoch[0])
          ? static_cast<double>(fix.epoch - state.relocEpoch[0])
          : 0.0;
  if (state.relocCount >= 3 && relocSpanSec >= th.relocateMinSpanSec) {
    const double centerLat =
        median3(state.relocLat[0], state.relocLat[1], state.relocLat[2]);
    const double centerLon =
        median3(state.relocLon[0], state.relocLon[1], state.relocLon[2]);
    for (uint8_t i = 0; i < 3; ++i) {  // ordered history for route fidelity
      r.historyLat[i] = state.relocLat[i];
      r.historyLon[i] = state.relocLon[i];
      r.historyEpoch[i] = state.relocEpoch[i];
      r.historySpeedValid[i] = state.relocSpeedValid[i];
      r.historySpeedKmh[i] = state.relocSpeedKmh[i];
    }
    r.historyCount = 3;
    state.anchorLat = centerLat;
    state.anchorLon = centerLon;
    state.lastLat = centerLat;
    state.lastLon = centerLon;
    state.lastEpoch = fix.epoch;
    state.relocCount = 0;
    r.decision = MovementDecision::RelocatedStationary;
    r.reportAnchor = true;
    return r;
  }
  r.decision = MovementDecision::MoveCandidate;
  r.reportAnchor = true;
  return r;
}

AnchorEstimate feedAnchorSample(const AnchorSample& sample, uint32_t nowMs,
                                const AnchorThresholds& th, AnchorState& st,
                                double& outAnchorLat, double& outAnchorLon) {
  AnchorEstimate est;

  // Once established the anchor is final FOR THIS ESTIMATOR: the movement policy
  // owns every later change (relocation), never this function. Re-feeding a
  // sample is therefore idempotent.
  if (st.hasAnchor) {
    outAnchorLat = st.anchorLat;
    outAnchorLon = st.anchorLon;
    est.outcome = AnchorOutcome::Established;
    est.acceptedSamples = st.count;
    est.keptSamples = st.count;
    est.anchorLat = st.anchorLat;
    est.anchorLon = st.anchorLon;
    return est;
  }

  // --- The window is bounded in TIME, so a stuck window cannot live forever --
  // The activity is tracked with an EXPLICIT flag, never with a
  // `windowStartMs == 0` sentinel: a legitimate clock reading of 0 (very early
  // after boot) must not prevent a window from starting or expiring.
  bool expired = false;
  if (!st.windowActive) {
    st.windowActive = true;
    st.windowStartMs = nowMs;
  } else if (th.windowMs > 0 &&
             elapsedMs(nowMs, st.windowStartMs) >= th.windowMs) {
    resetAnchorWindow(st);
    st.windowActive = true;
    st.windowStartMs = nowMs;
    expired = true;
  }

  const auto syncCounters = [&]() {
    est.acceptedSamples = st.count;
    est.duplicateSamples = clampToU8(st.duplicates);
    est.untimedSamples = clampToU8(st.untimed);
  };

  // --- A sample with NO GNSS time can never prove a DISTINCT measurement -----
  if (sample.epoch == 0) {
    ++st.untimed;
    syncCounters();
    est.outcome =
        expired ? AnchorOutcome::WindowExpired : AnchorOutcome::Collecting;
    return est;
  }

  // --- The SAME GNSS time is NEVER counted twice -----------------------------
  // A re-read of one measurement is not new evidence: counting it would let a
  // single fix masquerade as a whole cluster.
  for (uint8_t i = 0; i < st.count; ++i) {
    if (st.sample[i].epoch == sample.epoch) {
      ++st.duplicates;
      syncCounters();
      est.outcome =
          expired ? AnchorOutcome::WindowExpired : AnchorOutcome::Collecting;
      return est;
    }
  }

  if (st.count < kMaxAnchorSamples) {
    st.sample[st.count] = sample;
    ++st.count;
  }
  syncCounters();

  // --- The window is ALSO bounded by the samples' OWN verified GNSS times ----
  // The boot-clock bound above says nothing about the AGE of the measurements in
  // the window, so a late-returning OLD sample could keep a stale window alive
  // and widen the estimate with measurements that no longer belong together. The
  // GNSS timestamps are directly comparable to each other (unlike millis()), so
  // the retained samples may span at most windowMs of MEASURED time. A wider
  // window is DISCARDED and restarted from THIS sample -- never extended.
  uint32_t newestEpoch = st.sample[0].epoch;
  uint32_t oldestEpoch = st.sample[0].epoch;
  for (uint8_t i = 1; i < st.count; ++i) {
    if (st.sample[i].epoch > newestEpoch) {
      newestEpoch = st.sample[i].epoch;
    }
    if (st.sample[i].epoch < oldestEpoch) {
      oldestEpoch = st.sample[i].epoch;
    }
  }
  if (th.windowMs > 0 && (newestEpoch - oldestEpoch) > th.windowMs / 1000u) {
    resetAnchorWindow(st);
    st.windowActive = true;
    st.windowStartMs = nowMs;
    st.sample[0] = sample;  // the fresh window holds exactly THIS sample
    st.count = 1;
    syncCounters();
    est.outcome = AnchorOutcome::WindowExpired;
    return est;
  }

  if (st.count < th.sampleGoal || st.count < th.minKept) {
    est.outcome =
        expired ? AnchorOutcome::WindowExpired : AnchorOutcome::Collecting;
    return est;
  }

  // --- 1) Robust centre: the per-axis MEDIAN of the retained samples --------
  double lats[kMaxAnchorSamples];
  double lons[kMaxAnchorSamples];
  for (uint8_t i = 0; i < st.count; ++i) {
    lats[i] = st.sample[i].lat;
    lons[i] = st.sample[i].lon;
  }
  sortSmall(lats, st.count);
  sortSmall(lons, st.count);
  const double centreLat = medianSorted(lats, st.count);
  const double centreLon = medianSorted(lons, st.count);

  // --- 2) MAD-style outlier rejection around that centre --------------------
  double dist[kMaxAnchorSamples];
  double sortedDist[kMaxAnchorSamples];
  for (uint8_t i = 0; i < st.count; ++i) {
    dist[i] = haversineMeters(centreLat, centreLon, st.sample[i].lat,
                              st.sample[i].lon);
    sortedDist[i] = dist[i];
  }
  sortSmall(sortedDist, st.count);
  const double medianDist = medianSorted(sortedDist, st.count);
  const double cutM = th.madK * medianDist;

  bool keep[kMaxAnchorSamples];
  uint8_t kept = 0;
  uint8_t dropped = 0;
  double worstRejectedM = -1.0;
  for (uint8_t i = 0; i < st.count; ++i) {
    // A sample is an outlier only when it is BOTH far in absolute terms AND far
    // compared with the rest of the cluster. Either test alone would fire on a
    // healthy, very tight cluster whose spread is pure noise.
    const bool isOutlier = dist[i] > th.outlierFloorM && dist[i] > cutM;
    keep[i] = !isOutlier;
    if (keep[i]) {
      ++kept;
    } else {
      ++dropped;
      if (dist[i] > worstRejectedM) {
        worstRejectedM = dist[i];
      }
    }
  }
  est.outlierSamples = dropped;
  est.rejectedM = worstRejectedM;

  // --- 3) An inconsistent / insufficient set produces NO anchor -------------
  double spread = 0.0;
  double maxRadius = 0.0;
  for (uint8_t i = 0; i < st.count; ++i) {
    if (!keep[i]) {
      continue;
    }
    if (dist[i] > maxRadius) {
      maxRadius = dist[i];
    }
    for (uint8_t j = static_cast<uint8_t>(i + 1); j < st.count; ++j) {
      if (!keep[j]) {
        continue;
      }
      const double d = haversineMeters(st.sample[i].lat, st.sample[i].lon,
                                       st.sample[j].lat, st.sample[j].lon);
      if (d > spread) {
        spread = d;
      }
    }
  }
  est.spreadM = spread;
  est.maxRadiusM = maxRadius;
  est.keptSamples = kept;

  if (kept < th.minKept || spread > th.maxSpreadM) {
    // Honest failure: the window is DISCARDED (no point is guessed) so a fresh
    // set of distinct samples can be gathered. The dropped count stays visible.
    const uint16_t merged = static_cast<uint16_t>(st.outliers) + dropped;
    st.outliers = clampToU8(merged);
    resetAnchorWindow(st);
    est.outcome = AnchorOutcome::InsufficientSet;
    return est;
  }

  // --- 4) HDOP-weighted mean in LOCAL METRIC coordinates (bounded weights) ---
  double w[kMaxAnchorSamples];
  double totalW = 0.0;
  for (uint8_t i = 0; i < st.count; ++i) {
    if (!keep[i]) {
      w[i] = 0.0;
      continue;
    }
    double h = st.sample[i].hdop;
    if (!(h > 0.0)) {
      h = th.hdopCeil;  // unknown quality gets the LEAST influence, never more
    }
    if (h < th.hdopFloor) {
      h = th.hdopFloor;
    }
    if (h > th.hdopCeil) {
      h = th.hdopCeil;
    }
    w[i] = 1.0 / (h * h);
    totalW += w[i];
  }
  if (!(totalW > 0.0)) {
    resetAnchorWindow(st);
    est.outcome = AnchorOutcome::InsufficientSet;
    return est;
  }

  double share[kMaxAnchorSamples];
  for (uint8_t i = 0; i < st.count; ++i) {
    share[i] = keep[i] ? (w[i] / totalW) : 0.0;
  }
  // Cap every share and redistribute the surplus proportionally. Each pass caps
  // at least one share and the redistribution conserves the total (1.0), so the
  // loop is bounded and a stable solution always exists because
  // minKept x maxWeightFraction >= 1. A single outstanding fix can therefore
  // never dominate the anchor.
  const double cap =
      th.maxWeightFraction > 0.0 ? th.maxWeightFraction : 1.0;
  for (uint8_t pass = 0; pass < kMaxAnchorSamples; ++pass) {
    double surplus = 0.0;
    uint8_t capped = 0;
    for (uint8_t i = 0; i < st.count; ++i) {
      if (keep[i] && share[i] > cap) {
        surplus += share[i] - cap;
        share[i] = cap;
        ++capped;
      }
    }
    if (capped == 0) {
      break;
    }
    double room = 0.0;
    for (uint8_t i = 0; i < st.count; ++i) {
      if (keep[i] && share[i] < cap) {
        room += share[i];
      }
    }
    if (!(room > 0.0)) {
      break;  // unreachable while kept >= minKept (cap x minKept >= 1)
    }
    for (uint8_t i = 0; i < st.count; ++i) {
      if (keep[i] && share[i] < cap) {
        share[i] += surplus * (share[i] / room);
      }
    }
  }

  double dEastM = 0.0;
  double dNorthM = 0.0;
  for (uint8_t i = 0; i < st.count; ++i) {
    if (!keep[i]) {
      continue;
    }
    double e = 0.0;
    double nn = 0.0;
    localMetres(st.sample[i].lat, st.sample[i].lon, centreLat, centreLon, e, nn);
    dEastM += share[i] * e;
    dNorthM += share[i] * nn;
  }
  const double mPerDegLon =
      kMetresPerDegreeLat * std::cos(centreLat * kDegToRadLocal);
  const double outLat = centreLat + dNorthM / kMetresPerDegreeLat;
  const double outLon = (std::fabs(mPerDegLon) > 1e-6)
                            ? (centreLon + dEastM / mPerDegLon)
                            : centreLon;

  st.hasAnchor = true;
  st.anchorLat = outLat;
  st.anchorLon = outLon;
  outAnchorLat = outLat;
  outAnchorLon = outLon;

  // HDOP summary of the KEPT samples (diagnostics only; no coordinate).
  double hMin = -1.0;
  double hMax = -1.0;
  double hSum = 0.0;
  uint8_t hN = 0;
  for (uint8_t i = 0; i < st.count; ++i) {
    if (!keep[i]) {
      continue;
    }
    const double h = st.sample[i].hdop;
    if (h > 0.0) {
      if (hMin < 0.0 || h < hMin) {
        hMin = h;
      }
      if (h > hMax) {
        hMax = h;
      }
      hSum += h;
      ++hN;
    }
  }
  est.hdopMin = hMin;
  est.hdopMax = hMax;
  est.hdopMean = hN > 0 ? (hSum / static_cast<double>(hN)) : -1.0;
  est.anchorLat = outLat;
  est.anchorLon = outLon;
  est.outcome = AnchorOutcome::Established;
  return est;
}

QualityClass classifyMeasurementWithReason(bool present, bool countsParsed,
                                           bool dopParsed, int fixMode, int sats,
                                           double hdop, double pdop,
                                           const QualityThresholds& th,
                                           QualityReason& reason) {
  // PARSE / FIELD VALIDITY FIRST -- a field that was never parsed is NOT a
  // measured value and must never be reported as one.
  if (!present) {
    reason = QualityReason::NoLine;
    return QualityClass::Rejected;
  }
  if (!countsParsed) {
    reason = QualityReason::ParseFailed;  // the layout was not recognised
    return QualityClass::Rejected;
  }
  if (!dopParsed) {
    reason = QualityReason::DopMissing;  // recognised layout, DOP trio missing
    return QualityClass::Rejected;
  }
  return classifyQualityWithReason(fixMode, sats, hdop, pdop, th, reason);
}

QualityClass classifyQualityWithReason(int fixMode, int sats, double hdop,
                                       double pdop, const QualityThresholds& th,
                                       QualityReason& reason) {
  // A non-3D mode can never be Good or Fair.
  if (fixMode < th.minFixMode) {
    reason = QualityReason::Not3d;
    return QualityClass::Rejected;
  }
  // Too few satellites can never be Good or Fair.
  if (sats < th.minSats) {
    reason = QualityReason::FewSats;
    return QualityClass::Rejected;
  }
  // A missing/zero DOP is not a quality; NaN also fails this test (NaN>0 == false).
  if (!(hdop > 0.0) || !(pdop > 0.0)) {
    reason = QualityReason::DopMissing;
    return QualityClass::Rejected;
  }
  if (hdop <= th.goodMaxHdop && pdop <= th.goodMaxPdop) {
    reason = QualityReason::None;
    return QualityClass::Good;
  }
  if (hdop <= th.fairMaxHdop && pdop <= th.fairMaxPdop) {
    reason = QualityReason::None;
    return QualityClass::Fair;
  }
  // Rejected by the DOP bounds: NAME which bound failed (HDOP takes precedence
  // when both are out). The DECISION is unchanged.
  reason = (hdop > th.fairMaxHdop) ? QualityReason::HdopAbove
                                    : QualityReason::PdopAbove;
  return QualityClass::Rejected;
}

QualityClass classifyQuality(int fixMode, int sats, double hdop, double pdop,
                             const QualityThresholds& th) {
  QualityReason r = QualityReason::None;
  return classifyQualityWithReason(fixMode, sats, hdop, pdop, th, r);
}

bool qualityAccept(QualityClass cls, const QualityThresholds& th) {
  if (cls == QualityClass::Good) {
    return true;
  }
  if (cls == QualityClass::Fair) {
    return th.allowFair;  // experimental policy; strict default = false
  }
  return false;
}

}  // namespace trackpolicy
