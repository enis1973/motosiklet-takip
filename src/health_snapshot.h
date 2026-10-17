#pragma once

#include <cstdint>
#include <string>

#include "health_report.h"

namespace tracker {
struct Status;
}

namespace healthreport {

// Identity/state that does not live in tracker::Status.
struct SourceIdentity {
  std::string id;
  std::string firmware;
  bool        bootValid = false;
  uint32_t    bootCount = 0;
};

// Maps the tracker's live Status to the COORDINATE-FREE health snapshot.
//
// IMPORTANT:
//   * `nowMs` is the monotonic millisecond clock used to project the trusted
//     reference and to compute measurement/send/observation ages.
//   * A cached `netReady`/`contextVerified` boolean is NOT connectivity
//     evidence. `netReady`/`tlsVerified` become Yes/No ONLY from a real,
//     completed observation (`hasNet/TlsObservation` + `...ObservationKnown`);
//     an inconclusive/failed verification stays `Unknown`. `net_age_s`/
//     `tls_age_s` come from the observation's monotonic time (Never if no
//     observation, never a fabricated 0).
//   * Position counters and health-report counters are kept SEPARATE: the
//     report fields are filled only from `healthReport*` (still 0/false and
//     unknown until a real health request exists), never from position data.
//   * The last PARSED measurement's field validity and quality label are mapped
//     from Status; the accepted-fix age uses `lastFixEpoch` only.
Snapshot snapshotFromTracker(const tracker::Status& st,
                             const SourceIdentity& src,
                             uint32_t nowMs);

}  // namespace healthreport
