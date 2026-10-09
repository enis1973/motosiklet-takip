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

}  // namespace

MovementResult evaluateMovement(const MovementFix& fix,
                                const MovementThresholds& th,
                                MovementState& state) {
  MovementResult r;
  r.gnssSpeedKmh = fix.speedValid ? fix.speedKmh : -1.0;

  // The caller normally SEEDS the anchor (median of three quality fixes) before
  // calling this. Without an anchor the fix becomes a placeholder anchor.
  if (!state.hasAnchor) {
    state.hasAnchor = true;
    state.anchorLat = fix.lat;
    state.anchorLon = fix.lon;
    state.moveCount = 0;
    state.relocCount = 0;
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
  const bool fixSpeedOk = fix.speedValid && fix.speedKmh >= th.gnssMoveSpeedKmh;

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
      state.calmCount = 0;
      r.decision = MovementDecision::StationaryAnchored;
      r.reportAnchor = true;
      return r;
    }
    r.decision = MovementDecision::StationaryAnchored;
    r.reportAnchor = true;
    return r;
  }

  // --- STATIONARY / movement ----------------------------------------------
  if (dist <= th.anchorRadiusM) {
    // Within the radius is stationary REGARDLESS of the (noisy) GNSS speed.
    state.moveCount = 0;
    state.relocCount = 0;
    r.decision = MovementDecision::StationaryAnchored;
    r.reportAnchor = true;
    return r;
  }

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
        state.moveCount = 0;  // inconsistent: restart the run
      }
    }
    if (state.moveCount < 3) {
      state.moveLat[state.moveCount] = fix.lat;
      state.moveLon[state.moveCount] = fix.lon;
      state.moveEpoch[state.moveCount] = fix.epoch;
      ++state.moveCount;
    }
    state.relocCount = 0;  // a high-speed fix is not part of a low-speed cluster
    if (state.moveCount >= 3) {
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

  // Low/invalid-speed sample beyond the radius: only the relocation cluster.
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
    state.relocCount = 0;
  }
  if (state.relocCount < 3) {
    state.relocLat[state.relocCount] = fix.lat;
    state.relocLon[state.relocCount] = fix.lon;
    state.relocEpoch[state.relocCount] = fix.epoch;
    ++state.relocCount;
  }
  if (state.relocCount >= 3) {
    const double centerLat =
        median3(state.relocLat[0], state.relocLat[1], state.relocLat[2]);
    const double centerLon =
        median3(state.relocLon[0], state.relocLon[1], state.relocLon[2]);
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

bool buildAnchor(const MovementFix& fix, double maxSpreadM, AnchorBuilder& b,
                 double& outAnchorLat, double& outAnchorLon) {
  if (b.hasAnchor) {
    outAnchorLat = b.anchorLat;
    outAnchorLon = b.anchorLon;
    return true;
  }
  if (b.count < 3) {
    b.lat[b.count] = fix.lat;
    b.lon[b.count] = fix.lon;
    ++b.count;
  }
  if (b.count < 3) {
    return false;
  }
  double spread = haversineMeters(b.lat[0], b.lon[0], b.lat[1], b.lon[1]);
  const double d02 = haversineMeters(b.lat[0], b.lon[0], b.lat[2], b.lon[2]);
  const double d12 = haversineMeters(b.lat[1], b.lon[1], b.lat[2], b.lon[2]);
  if (d02 > spread) {
    spread = d02;
  }
  if (d12 > spread) {
    spread = d12;
  }
  if (spread <= maxSpreadM) {
    b.hasAnchor = true;
    b.anchorLat = median3(b.lat[0], b.lat[1], b.lat[2]);
    b.anchorLon = median3(b.lon[0], b.lon[1], b.lon[2]);
    outAnchorLat = b.anchorLat;
    outAnchorLon = b.anchorLon;
    return true;
  }
  // Too scattered: reset the window and start again from THIS fix.
  b.count = 1;
  b.lat[0] = fix.lat;
  b.lon[0] = fix.lon;
  return false;
}

}  // namespace trackpolicy
