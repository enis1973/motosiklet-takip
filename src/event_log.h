#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// PERSISTENT EVENT LOG (Arduino-free, host-testable).
//
// WHY: when the USB link was absent, a location/send outage left NO trace, so a
// later reader could only GUESS what happened. runstate::Record keeps only the
// LAST transition (a handful of facts). This module adds a small, FIXED-CAPACITY,
// CIRCULAR log of coordinate-free EVENTS that survives a power cut, so the
// outage can be read back and attributed afterwards.
//
// DESIGN (every rule is a review requirement):
//   * fixed capacity (no partition change, no flash erase): the ring lives in
//     the EXISTING NVS partition; it overwrites the OLDEST slot when full;
//   * every record carries a VERSION, a SEQUENCE number, the BOOT index and an
//     INTEGRITY checksum, so the previous boot and the current boot are told
//     apart and a torn record is detected;
//   * a torn/corrupt record is SKIPPED on read: it can never destroy the older,
//     intact records;
//   * NO write per poll: repeated identical events are COALESCED into summaries
//     (first/last time, repeat count, optional min/max metric) held in a SMALL
//     POOL (kMaxPending distinct keys). A coalesced summary's window is BOUNDED:
//     a successful flush RESETS the entry, so its firstUp/lastUp/count describe
//     THAT window only (the start of history is never carried forward forever).
//     Pending events are never dropped on a storage failure (the entry stays
//     dirty and is retried);
//   * a STORAGE failure is counted and IGNORED -- it never stops the caller and
//     never reboots anything;
//   * the flash WRITE DURATION is measured (last/max), so wear-shaping is
//     observable;
//   * READING only ever READS: it never erases and never changes a modem
//     setting, and it does not require the tracking loop to finish.
//
// STRICT-PRIORITY OVERFLOW (every rule is a review requirement):
//   The ring holds records of MANY kinds. Every Kind has an explicit CLASS with
//   a strict priority (Critical > Event > Summary). When the ring is full:
//     * an incoming record may only overwrite a record of the SAME or a LOWER
//       priority class -- a Summary may overwrite only a Summary, an Event only
//       an Event or a Summary, and a Critical anything;
//     * within the chosen (lowest allowed) class the OLDEST record is replaced;
//     * if NO allowed victim exists (e.g. a Summary arrives and the ring holds
//       only Event/Critical records), the incoming record is DROPPED and counted
//       -- a low-priority record NEVER deletes a higher-priority one.
//   NO class is protected indefinitely: a SAME-class newcomer always replaces the
//   oldest record of that class.
//
// UTC SEMANTICS (never stamp a "sticky" time as the event time):
//   * the event's BOOT index and MONOTONIC time (uptimeMs) are ALWAYS present;
//   * the MEASUREMENT UTC (the fix's own time) and the EVENT UTC (the time the
//     event is attributed to) are SEPARATE fields with separate meaning;
//   * a LAST-KNOWN UTC is never presented as the event time: it must be flagged
//     (`kUtcLastKnown`) and carry its AGE (utcAgeMs, = now - when it was learned);
//   * a time DERIVED from the monotonic clock through a trusted anchor is marked
//     `kUtcProjected` (projected), never presented as a measured UTC;
//   * the downtime BETWEEN two boots is NOT representable here (each record
//     carries a per-boot monotonic clock), so it stays UNKNOWN; a reader detects
//     a boot change from the boot index and must NOT fabricate a gap.
//
// PRIVACY: records are coordinate-free. No latitude/longitude, no raw AT/NMEA,
// no URL, no IMEI, no APN value and no secret is ever stored or exported.
// ---------------------------------------------------------------------------

namespace eventlog {

// On-flash record format version. A reader that does not know the version treats
// the record as unreadable rather than guessing. Version 1 is retained: the new
// UTC fields are OPTIONAL keys, so a version-1 record written by an older image
// still decodes (its new fields default to "unknown").
constexpr uint8_t  kRecordVersion = 1;

// Ring capacity. Sized for the 20 KB NVS data partition (0x9000..0xE000): a
// <= 160-byte text record occupies <= 6 NVS data entries (32 B each), so 40
// records need <= 240 entries -- comfortably inside the partition's usable
// entry budget (the partition also holds the runstate record). Capacity is
// requested from the Store (see Store::capacity) so a test can use a smaller
// ring. A partition change or a flash erase is NOT required.
constexpr uint16_t kCapacity      = 40;
// Hard cap for ONE encoded record. Raised from 160 to carry the coordinate-free
// quality-rejection DIAGNOSTICS on flash: a <=224-byte value still occupies at
// most 7 NVS data entries (32 B), so 40 records need <=280 entries -- the SAME
// 20 KB NVS partition is used and NO partition change / erase is required.
constexpr size_t   kMaxRecordBytes = 224;  // hard cap for ONE encoded record
// Hard cap for the free-form text. Raised from 48 to carry the sparse SUMMARY's
// extra self-diagnostics (dropped / writeErrors / oldestPendingAgeMs) WITHOUT a new
// record type; the encoded record is STILL bounded by kMaxRecordBytes.
constexpr size_t   kMaxDetail      = 72;
// Distinct coalesced keys held at once. Enough for the steady mix (a no-fix
// note, the acquire-duration stage, a not-ready note, a failed-send note, a TLS
// note); a further distinct key forces the DIRTY entries to be flushed first
// (bounded). Pending entries are reset on a successful flush, so the pool does
// not stay saturated.
constexpr uint8_t  kMaxPending     = 6;

// Event kinds. Short, coordinate-free classes; they make a long wait explainable
// without a position. The names are stable: they are the on-flash `k=` value.
enum class Kind : uint8_t {
  Boot = 0,     // boot index, firmware stamp, reset reason, active policy
  Reset,        // a reset/panic was observed
  Policy,       // the active quality policy (STRICT / EXPERIMENTAL)
  GnssNoFix,    // no fix this cycle (coalesced)
  GnssFix,      // a validated fix (fix mode / sats / DOP)
  Quality,      // a GOOD/FAIR/Rejected TRANSITION (never every sample)
  Movement,     // a movement-decision TRANSITION
  Anchor,       // an anchor-outcome TRANSITION
  Sample,       // sampling / cadence summary
  Queue,        // queue depth + counters
  Stage,        // a bounded operation begin/end/result/duration
  Send,         // an HTTPS send attempt result
  Net,          // network recovery result
  Tls,          // TLS provisioning result
  Desync,       // AT-channel desync
  Recovery,     // bounded recovery result
  Storage,      // the persistent store itself failed
  Summary,      // a sparse periodic summary
};

// RECORD CLASS: the strict priority that decides WHICH slot is overwritten when
// the ring is full. Lower priority number == more important.
//   Critical: Boot, Reset, Policy, Storage, Desync, Recovery.
//   Event:    GnssFix, Send, Net, Tls, Quality, Queue, Movement, Anchor, Sample
//             -- a repetitive Summary can NEVER evict an Event.
//   Summary:  GnssNoFix, Stage, Summary -- evicts only a Summary; otherwise the
//             incoming summary is DROPPED (counted).
enum class RecordClass : uint8_t { Critical = 0, Event = 1, Summary = 2 };

// The class of a kind (the overflow policy is derived from it).
RecordClass classOf(Kind k);

// Short class name (for the console export / tests).
const char* classText(RecordClass c);

// Advisory ring-sizing hints (proportional so a test may use a small ring). NOTE:
// they are NOT used by the strict-priority eviction order -- the victim is chosen
// by CLASS (same-or-lower priority) and DROPPED when none is available.
uint16_t criticalReserve(uint16_t capacity);
uint16_t eventReserve(uint16_t capacity);
// Slots ALWAYS available to the Summary class. Without it, an accumulation of old
// Critical (Boot/Policy) and Event records can occupy the whole ring and STARVE the
// current session's sparse Summary entirely (a Summary may otherwise only recycle a
// Summary). Small and bounded (>= 1).
//
// LIMIT (documented, not a guarantee): a Summary can claim its reserve from the
// OLDEST EVENT only. So the reserve works while the ring holds AT LEAST ONE Event
// (e.g. the observed 17 Critical + 23 Event) -- a ring holding ONLY Critical records
// offers NO guarantee, because a Summary NEVER displaces a Critical.
uint16_t summaryReserve(uint16_t capacity);

const char* kindText(Kind k);
bool kindFromText(const std::string& text, Kind& out);

// Readable name of ONE packed DOP-status nibble: 0 unknown, 1 valid, 2 empty,
// 3 non-numeric, 4 not > 0, 5 > 50. A record WITHOUT the field reads as 0
// (unknown) -- "valid" is never inferred from its absence.
const char* dopStatusText(uint8_t code);

// UTC flag bits (see the UTC semantics note above).
enum : uint8_t {
  kUtcProjected = 0x01,  // the event UTC was DERIVED from the monotonic clock
  kUtcLastKnown = 0x02,  // the event UTC is a LAST-KNOWN value, not this event's
};

// SUMMARY flag bits: how a coalesced summary RELATES to the previous one. The log
// keeps "last known state" SEPARATE from the "pending summary window", so a flush
// reset never makes the next repeat look like a NEW state transition.
enum : uint8_t {
  // This window CONTINUES the last flushed state (same stateKey): it is the SAME
  // repetitive state, NOT a fresh transition.
  kSumContinuation = 0x01,
};

// QUALITY-DIAGNOSTIC flag bits: which fields of the LAST parsed measurement are
// VALID. A value is meaningful ONLY when its bit is set (never fabricated).
enum : uint8_t {
  kDiagFixMode  = 0x01,  // diagFixMode is valid
  kDiagSats     = 0x02,  // diagSats is valid
  kDiagHdop     = 0x04,  // diagHdop is valid
  kDiagPdop     = 0x08,  // diagPdop is valid
  kDiagMeasTime = 0x10,  // the measurement carried its OWN validated UTC (measUtc)
};

// ONE event to record. All fields are coordinate-free.
struct Event {
  Kind     kind      = Kind::Stage;
  uint32_t uptimeMs  = 0;      // monotonic time since this boot (always valid)
  uint32_t utcEpoch  = 0;      // EVENT UTC seconds; 0 = UNKNOWN (never fabricated)
  bool     coalescable = false;// identical repeats may be merged into ONE summary
  double   metric    = -1.0;   // optional quality metric (e.g. hdop) for min/max
  char     detail[kMaxDetail] = {0};  // short, coordinate-free text
  // --- UTC semantics (see the module note) ---
  uint32_t measUtcEpoch = 0;   // MEASUREMENT UTC (the fix's own time); 0 unknown
  uint8_t  utcFlags     = 0;   // kUtcProjected / kUtcLastKnown bits
  uint32_t utcAgeMs     = 0;   // age of the LAST-KNOWN utc when kUtcLastKnown set
  // --- repetitive-state semantics ---
  uint8_t  stateKey     = 0;   // 0 = not a repetitive state; else the state id
  uint8_t  summaryFlags = 0;   // kSumContinuation when this window CONTINUES the
                               // last flushed state (not a new transition)
  // --- quality-rejection diagnostics (coordinate-free; each with its OWN
  //     validity bit in diagFlags). Filled for a Quality (rejected) record. ---
  uint8_t  diagFlags = 0;        // kDiag* bits
  int      diagFixMode = -1;
  int      diagSats = -1;
  double   diagHdop = -1.0;
  double   diagPdop = -1.0;
  uint8_t  diagParseStatus = 3;  // 0 ok, 1 no-line, 2 unrecognised-layout, 3 n/a
  uint8_t  diagReason = 0;       // trackpolicy::QualityReason code
  // Per-field DOP status, packed: HIGH nibble PDOP / LOW nibble HDOP.
  // 0 unknown, 1 valid, 2 empty, 3 non-numeric, 4 not > 0, 5 > 50.
  uint8_t  diagDopStatus = 0;
  // Window PDOP min/max (the point's PDOP; -1 = none). HDOP min/max already travel
  // as metricMin/metricMax, so HDOP and PDOP each keep a clear min/max meaning.
  double   pdopMin = -1.0;
  double   pdopMax = -1.0;
};

// Storage backend result. `Empty` means "no record in this slot" and is NOT an
// error; `Error` is a real storage failure and is COUNTED but never fatal.
enum class ReadResult { Ok, Empty, Error };

// Storage backend abstraction. The device layer implements it over NVS; host
// tests use an in-memory fake (including a deliberately torn-write fake).
class Store {
 public:
  virtual ~Store() = default;
  virtual uint16_t   capacity() const = 0;
  virtual ReadResult read(uint16_t slot, std::string& out) = 0;
  virtual bool       write(uint16_t slot, const std::string& data) = 0;
};

// Coordinate-free counters that make the log's own behaviour observable.
struct Stats {
  uint32_t eventsRecorded  = 0;  // events accepted (incl. coalesced repeats)
  uint32_t writes          = 0;  // successful slot writes
  uint32_t writeErrors     = 0;  // failed writes (storage never fatal)
  uint32_t readErrors      = 0;  // reads that returned a storage ERROR
  uint32_t corruptSkipped  = 0;  // stored records rejected by the integrity check
  uint32_t summariesFlushed= 0;  // coalesced summaries actually written
  uint32_t coalesced       = 0;  // repeats merged into a pending summary
  uint32_t deferredByBudget= 0;  // events held back by the minimum write gap
  uint32_t pendingEvictions= 0;  // pool slot reused because the pool was full
  uint32_t overwritten     = 0;  // records overwritten by the ring
  uint32_t classEvictions  = 0;  // overwrites chosen by the CLASS policy (info)
  // Incoming records REJECTED because no allowed (same-or-lower priority) victim
  // existed -- they were DROPPED instead of deleting a more important record.
  uint32_t dropped         = 0;
  // Evictions broken down by the CLASS of the record that was LOST, so a caller
  // can see whether an important record was ever pushed out.
  uint32_t criticalEvicted = 0;
  uint32_t eventEvicted    = 0;
  uint32_t summaryEvicted  = 0;
  // Coalesced repeats whose pending window was persisted (one WRITE each); this is
  // the sparse summary write rate, NOT one write per repeat.
  uint32_t summaryWrites   = 0;
  // Writes broken down by class (Summary-class writes = writes - these two).
  uint32_t criticalWrites  = 0;
  uint32_t eventWrites     = 0;
  // A pending window that was DISCARDED to make room (bounded pool) -- reported,
  // never silent.
  uint32_t summaryDropped  = 0;
  uint32_t lastWriteUs     = 0;  // MEASURED duration of the last write
  uint32_t maxWriteUs      = 0;  // MEASURED longest write
};

// One decoded record (returned by readAll/export).
struct RecordView {
  bool        valid      = false;
  uint8_t     version    = 0;
  uint32_t    seq        = 0;
  uint32_t    boot       = 0;
  uint32_t    uptimeMs   = 0;
  uint32_t    utcEpoch   = 0;
  Kind        kind       = Kind::Stage;
  uint32_t    count      = 1;      // > 1 = coalesced summary
  uint32_t    firstUptimeMs = 0;
  double      metricMin  = -1.0;
  double      metricMax  = -1.0;
  std::string detail;
  std::string raw;
  // --- UTC semantics (mirror of Event) ---
  uint32_t    measUtcEpoch = 0;    // MEASUREMENT UTC (fix time), 0 = unknown
  uint8_t     utcFlags     = 0;    // kUtcProjected / kUtcLastKnown
  uint32_t    utcAgeMs     = 0;    // age of the last-known UTC, when flagged
  // --- repetitive-state semantics (mirror of Event) ---
  uint8_t     stateKey     = 0;    // 0 = not a repetitive state
  uint8_t     summaryFlags = 0;    // kSumContinuation when it continues the state
  // --- quality-rejection diagnostics (mirror of Event) ---
  uint8_t     diagFlags = 0;       // kDiag* bits
  int         diagFixMode = -1;
  int         diagSats = -1;
  double      diagHdop = -1.0;
  double      diagPdop = -1.0;
  uint8_t     diagParseStatus = 3;
  uint8_t     diagReason = 0;
  uint8_t     diagDopStatus = 0;   // packed PDOP/HDOP status (0 = unknown)
  double      pdopMin = -1.0;
  double      pdopMax = -1.0;

  bool diagFixModeValid() const { return (diagFlags & kDiagFixMode) != 0; }
  bool diagSatsValid() const { return (diagFlags & kDiagSats) != 0; }
  bool diagHdopValid() const { return (diagFlags & kDiagHdop) != 0; }
  bool diagPdopValid() const { return (diagFlags & kDiagPdop) != 0; }
  bool diagMeasTimeValid() const { return (diagFlags & kDiagMeasTime) != 0; }
  uint8_t diagPdopStatus() const { return (diagDopStatus >> 4) & 0x0F; }
  uint8_t diagHdopStatus() const { return diagDopStatus & 0x0F; }

  bool utcProjected() const { return (utcFlags & kUtcProjected) != 0; }
  bool utcLastKnown() const { return (utcFlags & kUtcLastKnown) != 0; }
  bool summaryContinuation() const { return (summaryFlags & kSumContinuation) != 0; }
  RecordClass cls() const { return classOf(kind); }
};

// ONE formatter for BOTH the device console dump and exportLines(). A record is
// rendered IDENTICALLY everywhere, so a diagnostic field written to flash can
// NEVER be lost in the dump. Old (v1) records format the same way (missing
// diagnostic fields show as "unknown").
std::string formatRecord(const RecordView& r, uint32_t currentBoot);

// Injected timing (host-testable; the device passes millis()/micros()).
using NowMsFn = uint32_t (*)();
using NowUsFn = uint32_t (*)();

class Log {
 public:
  // Write policy: the TECHNICAL floor between two writes and the SPARSE summary
  // cadence. A repeated state that never changes is persisted AT MOST once per
  // summaryIntervalMs -- never once per cycle.
  struct Options {
    uint32_t minWriteGapMs          = 250;    // floor between two writes
    uint32_t summaryIntervalMs      = 900000; // sparse summary cadence (15 min)
    bool     summaryIntervalEnabled = true;
  };

  Log() = default;
  Log(const Log&) = delete;
  Log& operator=(const Log&) = delete;

  void setOptions(const Options& o) { opts_ = o; }
  const Options& options() const { return opts_; }

  // Attach storage + timing and scan the existing ring. `bootIndex` identifies
  // THIS boot. A corrupt record is skipped; the OTHERS are still read. Returns
  // the number of valid records found.
  uint16_t begin(Store& store, NowMsFn nowMs, NowUsFn nowUs, uint32_t bootIndex);

  // Record ONE event. Coalescable repeats merge into the pending POOL; a
  // non-coalescable (transition) event flushes the DIRTY pool entries first.
  // Never throws, never blocks on a storage failure.
  void append(const Event& e);

  // Write every DIRTY pending summary NOW (bounded; safe at a clean shutdown).
  void flush();

  // SPARSE CADENCE: persist any pending summary whose window has aged past
  // Options::summaryIntervalMs. The tracking loop calls this once per cycle; it
  // is ALSO invoked from append(). Repeated no-fix/stage state therefore writes at
  // most one summary per interval, never one per cycle.
  void tick();

  // Decode the whole ring OLDEST -> NEWEST. READ ONLY: never erases, never
  // touches the modem, and does not depend on the tracking loop.
  void readAll(std::vector<RecordView>& out) const;

  // Human-readable export (one line per record, oldest -> newest). Records of a
  // boot other than `currentBoot` are tagged, so the PREVIOUS and the CURRENT
  // boot are clearly separated.
  void exportLines(uint32_t currentBoot, std::vector<std::string>& out) const;

  // A SHORT summary of the PREVIOUS session (records whose boot != currentBoot),
  // for the startup banner. Empty when no previous-session record exists.
  std::string previousSessionSummary(uint32_t currentBoot) const;

  const Stats& stats() const { return stats_; }
  uint32_t bootIndex() const { return boot_; }
  uint16_t count() const { return count_; }
  uint32_t nextSeq() const { return nextSeq_; }

  // Live count of records currently held, per class (for the banner/tests).
  uint16_t classCount(RecordClass c) const;

  // AGE (ms) of the OLDEST still-pending (RAM-only) summary window, or 0 when
  // none is pending. This is the amount that a SUDDEN power cut could lose; it is
  // a TARGET (bounded by Options::summaryIntervalMs) under successful storage and
  // a timely tick() -- NOT a guarantee when a write fails or the loop stalls.
  // Pair it with stats().writeErrors / stats().dropped to see the real bound.
  uint32_t oldestPendingAgeMs() const;

 private:
  // ONE coalesced summary held in the pool. `dirty` = changed since it was last
  // WRITTEN; `firstMs` is the FIRST occurrence of THIS (bounded) window.
  struct Pending {
    bool     used  = false;
    bool     dirty = false;
    Event    ev;
    uint32_t count   = 0;
    uint32_t firstMs = 0;
    double   mMin = -1.0;
    double   mMax = -1.0;
  };

  // Encode ONE record into `out`; false when it would not fit the byte budget.
  bool encode(uint32_t seq, uint32_t boot, const Event& eLike, uint32_t count,
              uint32_t firstUptimeMs, double metricMin, double metricMax,
              const std::string& detail, std::string& out) const;
  // Result of placing one record.
  enum class Place { Placed, Dropped, Error };
  // Choose the slot to overwrite when the ring is full. Returns -1 when NO
  // allowed victim exists (same-or-lower priority) -- the incoming record must
  // then be DROPPED rather than delete a more important one.
  int16_t chooseVictimSlot(Kind incoming, RecordClass& outClass) const;
  uint16_t freeSlot() const;
  // Place ONE record for `kind` (routes to the class-appropriate victim, or DROPS
  // it when no allowed victim exists).
  Place placeRecord(Kind kind, uint32_t seq, uint32_t boot, // NOLINT(readability)
                    const Event& e, uint32_t count, uint32_t firstUptimeMs,
                    double metricMin, double metricMax, const std::string& detail);
  // Persist the pending summaries whose window has aged past the sparse interval.
  void flushExpired();
  int  findPending(Kind kind, const char* detail, uint8_t diagDopStatus) const;
  int  freePending() const;
  int  oldestPending() const;
  void startPending(int idx, const Event& e);
  void mergePending(int idx, const Event& e);
  bool flushOnePending(int idx);
  bool flushDirtyPending();  // writes every DIRTY entry; false if any write failed
  void writeTransition(const Event& e);
  // Decode ONE stored record; false when it is torn/corrupt or an unknown
  // version. Never throws.
  bool parse(const std::string& raw, RecordView& out) const;

  Store*   store_  = nullptr;
  NowMsFn  nowMs_  = nullptr;
  NowUsFn  nowUs_  = nullptr;
  uint32_t boot_   = 0;
  uint32_t nextSeq_ = 0;
  uint16_t count_  = 0;         // valid records currently in the ring
  uint32_t lastWriteMs_ = 0;    // 0 = nothing written yet this boot
  bool     started_ = false;
  Options  opts_;               // write policy (gap + sparse cadence)
  // LAST KNOWN STATE (kept SEPARATE from the pending windows): the stateKey of the
  // last PERSISTED summary. A later window with the same stateKey is a
  // CONTINUATION, not a new transition. -1 == no state known (a real transition
  // clears it).
  int      lastFlushedStateKey_ = -1;
  mutable Stats stats_;         // mutable so CONST readers can count read errors

  // Live slot map (kept in sync on begin + every write) so the class-aware
  // victim can be chosen without another read pass.
  bool     slotUsed_[kCapacity] = {false};
  uint32_t slotSeq_[kCapacity]  = {0};
  uint8_t  slotCls_[kCapacity]  = {0};
  // WHICH BOOT each slot's record belongs to. Used ONLY to tell an OLD boot's
  // per-boot Critical records (Boot + Policy) apart from THIS boot's, so old
  // accumulation cannot permanently squeeze the Event/Summary area.
  uint32_t slotBoot_[kCapacity] = {0};
  uint16_t liveByClass_[3]      = {0};

  Pending pending_[kMaxPending];  // small pool of coalesced summaries
};

// Bounded minimum gap between two writes of the ring. Two events closer than
// this are folded into the pending summary instead of consuming flash twice.
constexpr uint32_t kMinWriteGapMs = 250;

}  // namespace eventlog
