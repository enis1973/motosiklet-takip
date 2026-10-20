#include "event_log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// ---------------------------------------------------------------------------
// On-flash encoding (deliberately trivial so corruption is detected, never
// mistaken for data). ONE line, '|'-separated key=value tokens:
//
//   v1|s=<seq:hex>|b=<boot:hex>|u=<uptimeMs:hex>|t=<eventUtc:hex>|k=<kind>|
//   c=<count:hex>|f=<firstUptimeMs:hex>|mn=<metric*100>|mx=<metric*100>|
//   mu=<measurementUtc:hex>|uf=<utcFlags:hex>|ua=<utcAgeMs:hex>|d=<detail>|
//   x=<crc16:hex>
//
// `mu`/`uf`/`ua` are the UTC-semantics fields and are OPTIONAL: a version-1
// record written before they existed decodes with them defaulting to "unknown".
// The CRC-16/CCITT field covers EVERYTHING before it, so a torn or truncated
// record fails the check and is skipped instead of being parsed as data. The
// version token ('v1') is validated too: an unknown version is treated as
// unreadable rather than guessed.
// ---------------------------------------------------------------------------

namespace eventlog {

namespace {

uint16_t crc16(const char* data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; ++i) {
    crc ^= static_cast<uint16_t>(static_cast<unsigned char>(data[i])) << 8;
    for (int b = 0; b < 8; ++b) {
      crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021)
                           : static_cast<uint16_t>(crc << 1);
    }
  }
  return crc;
}

std::string sanitize(const std::string& in, size_t maxLen) {
  std::string out;
  out.reserve(in.size());
  for (char c : in) {
    if (c == '|' || c == '\r' || c == '\n') {
      out.push_back('_');
    } else {
      out.push_back(c);
    }
    if (out.size() >= maxLen) {
      break;
    }
  }
  return out;
}

std::string hex32(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%lX", static_cast<unsigned long>(v));
  return std::string(buf);
}

// The metric is stored as HUNDREDTHS so the encoding stays locale-independent
// and short. -1 means "no metric".
std::string metricText(double m) {
  if (m < 0.0) {
    return "-1";
  }
  long v = std::lround(m * 100.0);
  if (v < 0) {
    v = 0;
  }
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%ld", v);
  return std::string(buf);
}

double metricFromText(const std::string& t) {
  if (t.empty() || t == "-1") {
    return -1.0;
  }
  return static_cast<double>(std::strtol(t.c_str(), nullptr, 10)) / 100.0;
}

std::string fmtMetric(double m) {
  if (m < 0.0) {
    return "-";
  }
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%.2f", m);
  return std::string(buf);
}

}  // namespace

// --- class / priority ------------------------------------------------------

RecordClass classOf(Kind k) {
  switch (k) {
    case Kind::Boot:
    case Kind::Reset:
    case Kind::Policy:
    case Kind::Storage:
    case Kind::Desync:
    case Kind::Recovery:
      return RecordClass::Critical;
    case Kind::GnssFix:
    case Kind::Send:
    case Kind::Net:
    case Kind::Tls:
    case Kind::Quality:
    case Kind::Queue:
    case Kind::Movement:
    case Kind::Anchor:
    case Kind::Sample:
      return RecordClass::Event;
    case Kind::GnssNoFix:
    case Kind::Stage:
    case Kind::Summary:
      return RecordClass::Summary;
  }
  return RecordClass::Summary;
}

const char* classText(RecordClass c) {
  switch (c) {
    case RecordClass::Critical: return "critical";
    case RecordClass::Event:    return "event";
    case RecordClass::Summary:  return "summary";
  }
  return "summary";
}

uint16_t criticalReserve(uint16_t capacity) {
  const uint16_t r = static_cast<uint16_t>(capacity / 10u);
  return r < 1u ? 1u : r;
}

uint16_t eventReserve(uint16_t capacity) {
  const uint16_t r = static_cast<uint16_t>(capacity / 4u);
  return r < 2u ? 2u : r;
}

const char* kindText(Kind k) {
  switch (k) {
    case Kind::Boot:     return "Boot";
    case Kind::Reset:    return "Reset";
    case Kind::Policy:   return "Policy";
    case Kind::GnssNoFix:return "GnssNoFix";
    case Kind::GnssFix:  return "GnssFix";
    case Kind::Quality:  return "Quality";
    case Kind::Movement: return "Movement";
    case Kind::Anchor:   return "Anchor";
    case Kind::Sample:   return "Sample";
    case Kind::Queue:    return "Queue";
    case Kind::Stage:    return "Stage";
    case Kind::Send:     return "Send";
    case Kind::Net:      return "Net";
    case Kind::Tls:      return "Tls";
    case Kind::Desync:   return "Desync";
    case Kind::Recovery: return "Recovery";
    case Kind::Storage:  return "Storage";
    case Kind::Summary:  return "Summary";
  }
  return "Unknown";
}

bool kindFromText(const std::string& text, Kind& out) {
  static const struct { const char* t; Kind k; } kTable[] = {
      {"Boot", Kind::Boot},         {"Reset", Kind::Reset},
      {"Policy", Kind::Policy},     {"GnssNoFix", Kind::GnssNoFix},
      {"GnssFix", Kind::GnssFix},   {"Quality", Kind::Quality},
      {"Movement", Kind::Movement}, {"Anchor", Kind::Anchor},
      {"Sample", Kind::Sample},     {"Queue", Kind::Queue},
      {"Stage", Kind::Stage},       {"Send", Kind::Send},
      {"Net", Kind::Net},           {"Tls", Kind::Tls},
      {"Desync", Kind::Desync},     {"Recovery", Kind::Recovery},
      {"Storage", Kind::Storage},   {"Summary", Kind::Summary},
  };
  for (const auto& e : kTable) {
    if (text == e.t) {
      out = e.k;
      return true;
    }
  }
  return false;
}

uint16_t Log::classCount(RecordClass c) const {
  return liveByClass_[static_cast<uint8_t>(c)];
}

uint32_t Log::oldestPendingAgeMs() const {
  if (nowMs_ == nullptr) {
    return 0;
  }
  bool any = false;
  uint32_t oldestFirst = 0;
  for (uint8_t i = 0; i < kMaxPending; ++i) {
    if (pending_[i].used && pending_[i].dirty) {
      if (!any || pending_[i].firstMs < oldestFirst) {
        any = true;
        oldestFirst = pending_[i].firstMs;
      }
    }
  }
  if (!any) {
    return 0;
  }
  return static_cast<uint32_t>(nowMs_() - oldestFirst);  // wraparound-safe
}

// --- lifecycle -------------------------------------------------------------

uint16_t Log::begin(Store& store, NowMsFn nowMs, NowUsFn nowUs,
                    uint32_t bootIndex) {
  store_ = &store;
  nowMs_ = nowMs;
  nowUs_ = nowUs;
  boot_ = bootIndex;
  nextSeq_ = 0;
  count_ = 0;
  lastWriteMs_ = 0;
  started_ = false;
  lastFlushedStateKey_ = -1;  // no state known yet this boot
  for (uint8_t i = 0; i < kMaxPending; ++i) {
    pending_[i] = Pending{};
  }
  for (uint16_t i = 0; i < kCapacity; ++i) {
    slotUsed_[i] = false;
    slotSeq_[i] = 0;
    slotCls_[i] = 0;
    slotBoot_[i] = 0;
  }
  for (uint8_t c = 0; c < 3; ++c) {
    liveByClass_[c] = 0;
  }

  const uint16_t cap = store.capacity();
  uint32_t maxSeq = 0;
  bool any = false;
  for (uint16_t i = 0; i < cap && i < kCapacity; ++i) {
    std::string raw;
    const ReadResult rr = store.read(i, raw);
    if (rr == ReadResult::Error) {
      ++stats_.readErrors;  // a REAL storage error, counted apart from empty
      continue;
    }
    if (rr != ReadResult::Ok) {
      continue;  // EMPTY slot (key absent / zero length): normal
    }
    RecordView rv;
    if (!parse(raw, rv)) {
      ++stats_.corruptSkipped;  // torn/invalid: skipped, the rest stay readable
      continue;
    }
    ++count_;
    const uint8_t c = static_cast<uint8_t>(classOf(rv.kind));
    slotUsed_[i] = true;
    slotSeq_[i] = rv.seq;
    slotCls_[i] = c;
    slotBoot_[i] = rv.boot;
    ++liveByClass_[c];
    if (!any || rv.seq > maxSeq) {
      maxSeq = rv.seq;
      any = true;
    }
  }
  nextSeq_ = any ? maxSeq + 1 : 0;
  return count_;
}

const char* dopStatusText(uint8_t code) {
  switch (code & 0x0F) {
    case 1: return "valid";
    case 2: return "empty";
    case 3: return "nonnum";
    case 4: return "nonpos";
    case 5: return "gt50";
    default: return "unknown";
  }
}

// A window is keyed by kind + detail AND by the packed per-field DOP status, so two
// rejections that differ ONLY in which DOP field failed can never be merged.
int Log::findPending(Kind kind, const char* detail, uint8_t diagDopStatus) const {
  for (uint8_t i = 0; i < kMaxPending; ++i) {
    if (pending_[i].used && pending_[i].ev.kind == kind &&
        pending_[i].ev.diagDopStatus == diagDopStatus &&
        std::strncmp(pending_[i].ev.detail, detail, kMaxDetail) == 0) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int Log::freePending() const {
  for (uint8_t i = 0; i < kMaxPending; ++i) {
    if (!pending_[i].used) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int Log::oldestPending() const {
  int best = -1;
  uint32_t bestFirst = 0;
  for (uint8_t i = 0; i < kMaxPending; ++i) {
    if (!pending_[i].used) {
      continue;
    }
    if (best < 0 || pending_[i].firstMs < bestFirst) {
      best = static_cast<int>(i);
      bestFirst = pending_[i].firstMs;
    }
  }
  return best;
}

void Log::startPending(int idx, const Event& e) {
  if (idx < 0) {
    return;
  }
  if (pending_[idx].used) {
    ++stats_.pendingEvictions;  // the pool slot was reused before it was clean
    ++stats_.summaryDropped;    // a pending window was DISCARDED: reported
  }
  pending_[idx].used = true;
  pending_[idx].dirty = true;
  pending_[idx].ev = e;
  pending_[idx].count = 1;
  pending_[idx].firstMs = e.uptimeMs;   // the FIRST occurrence of THIS window
  pending_[idx].mMin = e.metric >= 0.0 ? e.metric : -1.0;
  pending_[idx].mMax = e.metric >= 0.0 ? e.metric : -1.0;
  // PDOP seed for THIS window (its OWN min/max meaning).
  pending_[idx].ev.pdopMin = (e.diagFlags & kDiagPdop) ? e.diagPdop : -1.0;
  pending_[idx].ev.pdopMax = pending_[idx].ev.pdopMin;
}

void Log::mergePending(int idx, const Event& e) {
  Pending& p = pending_[idx];
  ++p.count;
  // Keep BOTH ends: firstMs stays the FIRST occurrence, uptimeMs the LAST.
  p.ev.uptimeMs = e.uptimeMs;
  if (e.utcEpoch != 0) {
    p.ev.utcEpoch = e.utcEpoch;
    p.ev.utcFlags = e.utcFlags;
    p.ev.utcAgeMs = e.utcAgeMs;
  }
  if (e.measUtcEpoch != 0) {
    p.ev.measUtcEpoch = e.measUtcEpoch;
  }
  if (e.metric >= 0.0) {
    if (p.mMin < 0.0 || e.metric < p.mMin) {
      p.mMin = e.metric;
    }
    if (e.metric > p.mMax) {
      p.mMax = e.metric;
    }
  }
  // PDOP min/max for THIS window (kept separate from HDOP's mMin/mMax).
  if ((e.diagFlags & kDiagPdop) != 0) {
    if (p.ev.pdopMin < 0.0 || e.diagPdop < p.ev.pdopMin) {
      p.ev.pdopMin = e.diagPdop;
    }
    if (e.diagPdop > p.ev.pdopMax) {
      p.ev.pdopMax = e.diagPdop;
    }
  }
  // Keep the LAST parsed measurement's diagnostics (like the UTC). The window's
  // KEY already pins ONE rejection reason, so reasons are never mixed.
  if (e.diagFlags != 0 || e.diagParseStatus != 3 || e.diagReason != 0 ||
      e.diagDopStatus != 0) {
    p.ev.diagFlags = e.diagFlags;
    p.ev.diagFixMode = e.diagFixMode;
    p.ev.diagSats = e.diagSats;
    p.ev.diagHdop = e.diagHdop;
    p.ev.diagPdop = e.diagPdop;
    p.ev.diagParseStatus = e.diagParseStatus;
    p.ev.diagReason = e.diagReason;
    p.ev.diagDopStatus = e.diagDopStatus;
  }
  p.dirty = true;
}

bool Log::flushOnePending(int idx) {
  Pending& p = pending_[idx];
  if (!p.used || !p.dirty) {
    return true;
  }
  // CONTINUATION vs TRANSITION: if this window carries the SAME stateKey as the
  // last PERSISTED state (and nothing cleared it), it is a continuation of the
  // same repetitive state -- NOT a fresh transition. "Last known state" is held
  // separately from the pending window, so the window RESET below never relabels
  // the next repeat as a new state.
  uint8_t sf = 0;
  if (p.ev.stateKey != 0 &&
      lastFlushedStateKey_ == static_cast<int>(p.ev.stateKey)) {
    sf |= kSumContinuation;
  }
  p.ev.summaryFlags = sf;
  const Place r = placeRecord(p.ev.kind, nextSeq_, boot_, p.ev, p.count, p.firstMs,
                              p.mMin, p.mMax, std::string(p.ev.detail));
  if (r == Place::Placed) {
    ++stats_.summariesFlushed;
    ++stats_.summaryWrites;
    if (p.ev.stateKey != 0) {
      lastFlushedStateKey_ = static_cast<int>(p.ev.stateKey);
    }
    // BOUNDED WINDOW: a successful flush RESETS the entry, so the next window
    // starts fresh (its firstUp is the next occurrence, never the start of
    // history). A FAILED write keeps the entry dirty and is retried, so pending
    // events are never lost.
    pending_[idx] = Pending{};
    return true;
  }
  if (r == Place::Dropped) {
    // No same-or-lower priority victim existed: this summary is DROPPED (counted
    // in stats_.dropped) and its window is reset so it cannot grow without bound.
    // A DROP is a reported loss, NOT a retryable write failure.
    pending_[idx] = Pending{};
    return true;
  }
  return false;  // Place::Error: keep the entry dirty and retry it
}

bool Log::flushDirtyPending() {
  bool allOk = true;
  for (uint8_t i = 0; i < kMaxPending; ++i) {
    if (pending_[i].used && pending_[i].dirty) {
      if (!flushOnePending(i)) {
        allOk = false;  // kept dirty: retried on the next flush, never lost
      }
    }
  }
  return allOk;
}

void Log::writeTransition(const Event& e) {
  const bool critical = (e.kind == Kind::Boot || e.kind == Kind::Reset);
  const uint32_t now = (nowMs_ != nullptr) ? nowMs_() : 0;
  if (!critical && started_ && nowMs_ != nullptr &&
      (now - lastWriteMs_) < opts_.minWriteGapMs) {
    // Inside the technical floor: HOLD it in the pool (merged with an identical
    // key) instead of a second flash write; the next transition flushes it.
    int idx = findPending(e.kind, e.detail, e.diagDopStatus);
    if (idx < 0) {
      idx = freePending();
    }
    if (idx < 0) {
      (void)flushDirtyPending();
      idx = freePending();
    }
    if (idx < 0) {
      idx = oldestPending();
    }
    if (idx >= 0) {
      if (pending_[idx].used) {
        mergePending(idx, e);
      } else {
        startPending(idx, e);
      }
    }
    ++stats_.deferredByBudget;
    return;
  }
  Event ev = e;
  ev.pdopMin = (e.diagFlags & kDiagPdop) ? e.diagPdop : -1.0;
  ev.pdopMax = ev.pdopMin;
  const Place r = placeRecord(ev.kind, nextSeq_, boot_, ev, 1, ev.uptimeMs,
                              ev.metric, ev.metric, std::string(ev.detail));
  // A real transition (Boot/fix/send/error/...) ENDS the current repetitive
  // state: the NEXT window of a repetitive key starts a NEW state episode. Only a
  // PLACED transition ends it; a DROPPED or failed one does not.
  if (r == Place::Placed) {
    lastFlushedStateKey_ = -1;
  }
}

void Log::append(const Event& e) {
  ++stats_.eventsRecorded;
  // Own the SPARSE cadence: persist any window that has aged out, regardless of
  // whether the caller ever calls tick()/flush(). This keeps a repeated
  // no-fix/stage state from writing a summary every cycle.
  flushExpired();
  if (e.coalescable) {
    const int idx = findPending(e.kind, e.detail, e.diagDopStatus);
    if (idx >= 0) {
      mergePending(idx, e);
      ++stats_.coalesced;
      return;
    }
    int slot = freePending();
    if (slot < 0) {
      // Pool full: flush the DIRTY entries (bounded) to free a slot.
      (void)flushDirtyPending();
      slot = freePending();
    }
    if (slot < 0) {
      slot = oldestPending();  // storage failing: reuse the OLDEST slot
    }
    startPending(slot, e);
    return;
  }

  // A transition/one-shot event: flush EVERY dirty summary first, then write the
  // transition itself (or hold it when it lands inside the technical floor).
  (void)flushDirtyPending();
  writeTransition(e);
}

void Log::flush() { (void)flushDirtyPending(); }

// SPARSE CADENCE: persist a pending summary ONLY when its window has aged past
// the configured interval. A repeated state that never changes therefore writes
// at most one record per interval -- NOT one per cycle.
void Log::flushExpired() {
  if (!opts_.summaryIntervalEnabled || nowMs_ == nullptr) {
    return;
  }
  const uint32_t now = nowMs_();
  for (uint8_t i = 0; i < kMaxPending; ++i) {
    if (!pending_[i].used || !pending_[i].dirty) {
      continue;
    }
    const uint32_t age = now - pending_[i].firstMs;  // wraparound-safe delta
    // Only a window whose FIRST occurrence is in the PAST of `now` can expire.
    // The < 2^31 guard rejects a "future" firstMs (an unset/independent clock in a
    // test), so a spurious flush is impossible.
    if (age >= opts_.summaryIntervalMs && age < 0x80000000u) {
      (void)flushOnePending(i);
    }
  }
}

void Log::tick() { flushExpired(); }

// --- slot choice -----------------------------------------------------------

uint16_t Log::freeSlot() const {
  for (uint16_t i = 0; i < kCapacity; ++i) {
    if (!slotUsed_[i]) {
      return i;
    }
  }
  return 0;
}

// Summary RESERVE: at least this many slots are ALWAYS available to the Summary
// class, so an accumulation of old Critical (Boot/Policy) records can never starve
// the current session's sparse summary.
uint16_t summaryReserve(uint16_t capacity) {
  const uint16_t r = static_cast<uint16_t>(capacity / 5u);
  return r > 0u ? r : 1u;
}

int16_t Log::chooseVictimSlot(Kind incoming, RecordClass& outClass) const {
  const int inc = static_cast<int>(classOf(incoming));
  const int sumCls = static_cast<int>(RecordClass::Summary);
  const uint16_t reserve =
      summaryReserve(store_ != nullptr ? store_->capacity() : 0u);
  // EVENT AREA RECLAIM (BEFORE the per-class scan): while THIS boot's Event area
  // is still below the Event reserve, an incoming Event must GROW that area
  // instead of overwriting the Event that arrived a moment earlier -- otherwise
  // the area can never exceed ONE slot. It therefore reclaims the OLDEST Critical
  // record of a DIFFERENT boot. Once the reserve is full the normal policy applies
  // (the oldest Event is replaced). THIS boot's own Boot/Desync/Recovery and the
  // Summary reserve are never touched; no extra write, nothing erased.
  const uint16_t evReserve =
      eventReserve(store_ != nullptr ? store_->capacity() : 0u);
  if (inc == static_cast<int>(RecordClass::Event) &&
      liveByClass_[static_cast<uint8_t>(RecordClass::Event)] < evReserve) {
    uint16_t best = 0;
    uint32_t bestSeq = 0;
    bool found = false;
    for (uint16_t i = 0; i < kCapacity; ++i) {
      if (!slotUsed_[i] ||
          slotCls_[i] != static_cast<uint8_t>(RecordClass::Critical) ||
          slotBoot_[i] == boot_) {
        continue;  // not a Critical record, or one of THIS boot's: protected
      }
      if (!found || slotSeq_[i] < bestSeq) {
        found = true;
        best = i;
        bestSeq = slotSeq_[i];
      }
    }
    if (found) {
      outClass = RecordClass::Critical;
      return static_cast<int16_t>(best);
    }
  }
  // STRICT PRIORITY: the incoming record may only overwrite a record of the SAME
  // or a LOWER priority class. The victim class is the LOWEST-priority class
  // (largest index) at or below `inc` that holds a record; its OLDEST record is
  // chosen (per-class "oldest replace", never indefinite protection).
  for (int c = 2; c >= inc; --c) {
    // SUMMARY RESERVE: an Event/Critical newcomer may NOT push the live Summary
    // count below `reserve` -- that area is kept for the Summary class itself.
    if (c == sumCls && inc != sumCls &&
        liveByClass_[sumCls] <= reserve) {
      continue;
    }
    if (liveByClass_[c] == 0) {
      continue;
    }
    uint16_t best = 0;
    uint32_t bestSeq = 0;
    bool found = false;
    for (uint16_t i = 0; i < kCapacity; ++i) {
      if (slotUsed_[i] && slotCls_[i] == static_cast<uint8_t>(c)) {
        if (!found || slotSeq_[i] < bestSeq) {
          found = true;
          best = i;
          bestSeq = slotSeq_[i];
        }
      }
    }
    if (found) {
      outClass = static_cast<RecordClass>(c);
      return static_cast<int16_t>(best);
    }
  }
  // RECLAIM the reserved area: a Summary newcomer that found NO Summary victim (the
  // reserve is not full yet) may claim a reserved slot by displacing the OLDEST
  // EVENT -- NEVER a Critical. This is what lets an already-full legacy ring
  // ("17 Critical + 23 Event + 0 Summary") CONVERT without erasing NVS or clearing
  // the log, so the current session's summary becomes persistable.
  if (inc == sumCls && liveByClass_[sumCls] < reserve &&
      liveByClass_[static_cast<uint8_t>(RecordClass::Event)] > 0) {
    uint16_t best = 0;
    uint32_t bestSeq = 0;
    bool found = false;
    for (uint16_t i = 0; i < kCapacity; ++i) {
      if (slotUsed_[i] &&
          slotCls_[i] == static_cast<uint8_t>(RecordClass::Event)) {
        if (!found || slotSeq_[i] < bestSeq) {
          found = true;
          best = i;
          bestSeq = slotSeq_[i];
        }
      }
    }
    if (found) {
      outClass = RecordClass::Event;
      return static_cast<int16_t>(best);
    }
  }
  return -1;  // NO allowed victim: the incoming record must be DROPPED
}

// --- encoding --------------------------------------------------------------

bool Log::encode(uint32_t seq, uint32_t boot, const Event& eLike, uint32_t count,
                 uint32_t firstUptimeMs, double metricMin, double metricMax,
                 const std::string& detail, std::string& out) const {
  out.clear();
  out.reserve(160);
  out += 'v';
  out += static_cast<char>('0' + static_cast<int>(kRecordVersion));
  out += "|s="; out += hex32(seq);
  out += "|b="; out += hex32(boot);
  out += "|u="; out += hex32(eLike.uptimeMs);
  out += "|t="; out += hex32(eLike.utcEpoch);
  out += "|k="; out += kindText(eLike.kind);
  out += "|c="; out += hex32(count);
  out += "|f="; out += hex32(firstUptimeMs);
  out += "|mn="; out += metricText(metricMin);
  out += "|mx="; out += metricText(metricMax);
  out += "|mu="; out += hex32(eLike.measUtcEpoch);
  out += "|uf="; out += hex32(eLike.utcFlags);
  out += "|ua="; out += hex32(eLike.utcAgeMs);
  out += "|sk="; out += hex32(eLike.stateKey);
  out += "|sf="; out += hex32(eLike.summaryFlags);
  // PDOP window min/max (HDOP min/max already travel as metricMin/metricMax).
  out += "|pn="; out += metricText(eLike.pdopMin);
  out += "|px="; out += metricText(eLike.pdopMax);
  // Quality diagnostics of the LAST parsed measurement (only when present).
  if (eLike.diagFlags != 0 || eLike.diagParseStatus != 3 ||
      eLike.diagReason != 0 || eLike.diagDopStatus != 0) {
    out += "|q=";
    out += std::to_string(eLike.diagFixMode);
    out += ',';
    out += std::to_string(eLike.diagSats);
    out += ',';
    out += metricText(eLike.diagHdop);
    out += ',';
    out += metricText(eLike.diagPdop);
    out += ',';
    out += std::to_string(static_cast<unsigned>(eLike.diagParseStatus));
    out += ',';
    out += std::to_string(static_cast<unsigned>(eLike.diagReason));
    out += ',';
    out += std::to_string(static_cast<unsigned>(eLike.diagFlags));
    // 8th field: packed PDOP/HDOP status. Records written before it existed have
    // SEVEN fields and therefore decode as 0 (unknown) -- never as "valid".
    out += ',';
    out += std::to_string(static_cast<unsigned>(eLike.diagDopStatus));
  }
  out += "|d=";

  const size_t trailer = 7;  // "|x=XXXX"
  size_t avail = 0;
  if (out.size() + trailer < kMaxRecordBytes) {
    avail = kMaxRecordBytes - out.size() - trailer;
  }
  if (avail > kMaxDetail) {
    avail = kMaxDetail;
  }
  out += sanitize(detail, avail);

  char crcbuf[12];
  std::snprintf(crcbuf, sizeof(crcbuf), "|x=%04X",
                crc16(out.data(), out.size()));
  out += crcbuf;
  return out.size() <= kMaxRecordBytes;
}

// --- writing ---------------------------------------------------------------

Log::Place Log::placeRecord(Kind kind, uint32_t seq, uint32_t boot, const Event& e,
                            uint32_t count, uint32_t firstUptimeMs,
                            double metricMin, double metricMax,
                            const std::string& detail) {
  if (store_ == nullptr) {
    return Place::Error;
  }
  const uint16_t cap = store_->capacity();
  if (cap == 0) {
    return Place::Error;
  }

  std::string raw;
  if (!encode(seq, boot, e, count, firstUptimeMs, metricMin, metricMax, detail,
              raw)) {
    return Place::Error;  // cannot happen for the fixed budget; guarded anyway
  }

  const bool overwrite = (count_ >= cap);
  uint16_t slot = 0;
  uint8_t victimCls = 0;
  bool hadVictim = false;
  if (!overwrite) {
    slot = freeSlot();
  } else {
    RecordClass vc = RecordClass::Summary;
    const int16_t victim = chooseVictimSlot(kind, vc);
    if (victim < 0) {
      // STRICT PRIORITY: no same-or-lower class victim exists, so the incoming
      // record is DROPPED (and counted) -- a low-priority record NEVER deletes a
      // more important one. The sequence is NOT consumed (no gap).
      ++stats_.dropped;
      return Place::Dropped;
    }
    slot = static_cast<uint16_t>(victim);
    if (slotUsed_[slot] && slot < kCapacity) {
      hadVictim = true;
      victimCls = slotCls_[slot];
    }
  }
  if (slot >= kCapacity) {
    slot = freeSlot();
  }

  bool ok = false;
  if (nowUs_ != nullptr) {
    const uint32_t t0 = nowUs_();
    ok = store_->write(slot, raw);
    const uint32_t dt = nowUs_() - t0;  // wraparound-safe unsigned delta
    stats_.lastWriteUs = dt;
    if (dt > stats_.maxWriteUs) {
      stats_.maxWriteUs = dt;
    }
  } else {
    ok = store_->write(slot, raw);
  }

  if (!ok) {
    ++stats_.writeErrors;
    return Place::Error;  // the map is untouched: seq is NOT consumed
  }

  if (hadVictim) {
    if (liveByClass_[victimCls] > 0) {
      --liveByClass_[victimCls];
    }
    ++stats_.classEvictions;
    // Break the loss down by the CLASS that was pushed out, so a caller can tell
    // whether an important record was ever evicted (and by what pressure).
    if (victimCls == static_cast<uint8_t>(RecordClass::Critical)) {
      ++stats_.criticalEvicted;
    } else if (victimCls == static_cast<uint8_t>(RecordClass::Event)) {
      ++stats_.eventEvicted;
    } else {
      ++stats_.summaryEvicted;
    }
  }
  const uint8_t nc = static_cast<uint8_t>(classOf(kind));
  ++liveByClass_[nc];
  slotUsed_[slot] = true;
  slotSeq_[slot] = seq;
  slotCls_[slot] = nc;
  slotBoot_[slot] = boot;

  ++stats_.writes;
  if (nc == static_cast<uint8_t>(RecordClass::Critical)) {
    ++stats_.criticalWrites;
  } else if (nc == static_cast<uint8_t>(RecordClass::Event)) {
    ++stats_.eventWrites;
  }
  if (overwrite) {
    ++stats_.overwritten;  // the ring wrapped: the chosen victim was overwritten
  } else {
    ++count_;
  }
  ++nextSeq_;
  if (nowMs_ != nullptr) {
    lastWriteMs_ = nowMs_();
  }
  started_ = true;
  return Place::Placed;
}

// --- decoding --------------------------------------------------------------

bool Log::parse(const std::string& raw, RecordView& out) const {
  out = RecordView{};
  if (raw.size() < 8 || raw.size() > kMaxRecordBytes) {
    return false;
  }
  const size_t xpos = raw.rfind("|x=");
  if (xpos == std::string::npos || xpos + 7 != raw.size()) {
    return false;
  }
  const std::string prefix = raw.substr(0, xpos);
  const unsigned long want = std::strtoul(raw.c_str() + xpos + 3, nullptr, 16);
  if (crc16(prefix.data(), prefix.size()) != static_cast<uint16_t>(want)) {
    return false;
  }

  bool versionOk = false;
  size_t pos = 0;
  while (pos < prefix.size()) {
    size_t bar = prefix.find('|', pos);
    const std::string tok =
        prefix.substr(pos, bar == std::string::npos ? std::string::npos
                                                    : bar - pos);
    pos = (bar == std::string::npos) ? prefix.size() : bar + 1;
    if (tok.empty()) {
      continue;
    }
    if (tok[0] == 'v' && tok.size() == 2) {
      out.version = static_cast<uint8_t>(tok[1] - '0');
      versionOk = (out.version == kRecordVersion);
      continue;
    }
    const size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    const std::string key = tok.substr(0, eq);
    const std::string val = tok.substr(eq + 1);
    if (key == "s") {
      out.seq = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "b") {
      out.boot = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "u") {
      out.uptimeMs = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "t") {
      out.utcEpoch = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "c") {
      out.count = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "f") {
      out.firstUptimeMs =
          static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "mn") {
      out.metricMin = metricFromText(val);
    } else if (key == "mx") {
      out.metricMax = metricFromText(val);
    } else if (key == "mu") {
      out.measUtcEpoch =
          static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "uf") {
      out.utcFlags =
          static_cast<uint8_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "ua") {
      out.utcAgeMs =
          static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "sk") {
      out.stateKey =
          static_cast<uint8_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "sf") {
      out.summaryFlags =
          static_cast<uint8_t>(std::strtoul(val.c_str(), nullptr, 16));
    } else if (key == "pn") {
      out.pdopMin = metricFromText(val);
    } else if (key == "px") {
      out.pdopMax = metricFromText(val);
    } else if (key == "q") {
      // <fixMode>,<sats>,<hdop100>,<pdop100>,<parseStatus>,<reason>,<flags>
      long v[8] = {-1, -1, -1, -1, 3, 0, 0, -1};
      size_t st = 0;
      for (int i = 0; i < 8; ++i) {
        const size_t c = val.find(',', st);
        const std::string t =
            val.substr(st, c == std::string::npos ? std::string::npos : c - st);
        v[i] = t.empty() ? -1 : std::strtol(t.c_str(), nullptr, 10);
        if (c == std::string::npos) {
          break;
        }
        st = c + 1;
      }
      out.diagFixMode = static_cast<int>(v[0]);
      out.diagSats = static_cast<int>(v[1]);
      out.diagHdop = v[2] < 0 ? -1.0 : static_cast<double>(v[2]) / 100.0;
      out.diagPdop = v[3] < 0 ? -1.0 : static_cast<double>(v[3]) / 100.0;
      out.diagParseStatus = static_cast<uint8_t>(v[4] < 0 ? 3 : v[4]);
      out.diagReason = static_cast<uint8_t>(v[5] < 0 ? 0 : v[5]);
      out.diagFlags = static_cast<uint8_t>(v[6] < 0 ? 0 : v[6]);
      out.diagDopStatus = static_cast<uint8_t>(v[7] < 0 ? 0 : v[7]);
    } else if (key == "k") {
      Kind k = Kind::Stage;
      if (kindFromText(val, k)) {
        out.kind = k;
      }
    } else if (key == "d") {
      out.detail = val;
    }
  }
  if (!versionOk) {
    return false;
  }
  if (out.count == 0) {
    out.count = 1;
  }
  out.valid = true;
  out.raw = raw;
  return true;
}

void Log::readAll(std::vector<RecordView>& out) const {
  out.clear();
  if (store_ == nullptr) {
    return;
  }
  const uint16_t cap = store_->capacity();
  for (uint16_t i = 0; i < cap && i < kCapacity; ++i) {
    std::string raw;
    const ReadResult rr = store_->read(i, raw);
    if (rr == ReadResult::Error) {
      ++stats_.readErrors;  // a REAL storage error is counted, not hidden
      continue;
    }
    if (rr != ReadResult::Ok) {
      continue;  // an EMPTY slot is normal
    }
    RecordView rv;
    if (parse(raw, rv)) {
      out.push_back(rv);
    } else {
      ++stats_.corruptSkipped;  // torn/invalid stored record: skipped, counted
    }
  }
  std::sort(out.begin(), out.end(),
            [](const RecordView& a, const RecordView& b) {
              return a.seq < b.seq;
            });
}

std::string formatRecord(const RecordView& r, uint32_t currentBoot) {
  std::string line;
  char lead[32];
  std::snprintf(lead, sizeof(lead), "[%s] #%lu ",
                r.boot == currentBoot ? "cur" : "prev",
                static_cast<unsigned long>(r.seq));
  line += lead;
  line += "b="; line += std::to_string(r.boot);
  line += " up="; line += std::to_string(r.uptimeMs);
  // EVENT time: never a bare sticky value; UNKNOWN is stated plainly.
  line += " t=";
  line += (r.utcEpoch == 0) ? "unknown" : std::to_string(r.utcEpoch);
  if (r.utcProjected()) {
    line += "(projected)";
  }
  if (r.utcLastKnown()) {
    line += "(last-known age="; line += std::to_string(r.utcAgeMs); line += "ms)";
  }
  // MEASUREMENT time: SEPARATE from the event time. A rejected measurement whose
  // OWN UTC was not validated shows "unknown" (never inferred from elsewhere).
  line += " mu=";
  if (r.measUtcEpoch != 0) {
    line += std::to_string(r.measUtcEpoch);
  } else if (r.utcLastKnown()) {
    line += "unknown";  // no measurement time; only a last-known event time exists
  } else {
    line += "unknown";
  }
  line += " "; line += kindText(r.kind);
  if (r.summaryContinuation()) {
    line += " (cont)";
  }
  if (r.count > 1) {
    line += " x"; line += std::to_string(r.count);
    line += " t0="; line += std::to_string(r.firstUptimeMs);
  }
  // WINDOW metric min/max: HDOP and PDOP each keep a CLEAR, separate meaning; a
  // window shows the range over ITS OWN occurrences (first..last above).
  if (r.metricMin >= 0.0 || r.metricMax >= 0.0) {
    line += " hdop[min/max]="; line += fmtMetric(r.metricMin);
    line += "/"; line += fmtMetric(r.metricMax);
  }
  if (r.pdopMin >= 0.0 || r.pdopMax >= 0.0) {
    line += " pdop[min/max]="; line += fmtMetric(r.pdopMin);
    line += "/"; line += fmtMetric(r.pdopMax);
  }
  if (!r.detail.empty()) {
    line += " "; line += r.detail;
  }
  // QUALITY DIAGNOSTICS of the LAST parsed measurement; each field states its own
  // validity ("unknown" when the bit is clear). Coordinate-free.
  if (r.diagFlags != 0 || r.diagParseStatus != 3 || r.diagReason != 0) {
    line += " fm=";
    line += r.diagFixModeValid() ? std::to_string(r.diagFixMode) : "unknown";
    line += " sats=";
    line += r.diagSatsValid() ? std::to_string(r.diagSats) : "unknown";
    line += " hdop=";
    line += r.diagHdopValid() ? fmtMetric(r.diagHdop) : "unknown";
    line += " pdop=";
    line += r.diagPdopValid() ? fmtMetric(r.diagPdop) : "unknown";
    line += " parse="; line += std::to_string(static_cast<unsigned>(r.diagParseStatus));
    line += " reason="; line += std::to_string(static_cast<unsigned>(r.diagReason));
    // PER-FIELD DOP status: readable names. A record that predates the field shows
    // "unknown" for BOTH (0) -- never an inferred "valid".
    line += " pdopst="; line += dopStatusText(r.diagPdopStatus());
    line += " hdopst="; line += dopStatusText(r.diagHdopStatus());
  }
  return line;
}

void Log::exportLines(uint32_t currentBoot,
                      std::vector<std::string>& out) const {
  out.clear();
  std::vector<RecordView> recs;
  readAll(recs);
  for (const RecordView& r : recs) {
    out.push_back(formatRecord(r, currentBoot));
  }
}

std::string Log::previousSessionSummary(uint32_t currentBoot) const {
  std::vector<RecordView> recs;
  readAll(recs);

  uint32_t prevBoot = 0;
  bool any = false;
  for (const RecordView& r : recs) {
    if (r.boot == currentBoot) {
      continue;
    }
    if (!any || r.boot > prevBoot) {
      prevBoot = r.boot;
      any = true;
    }
  }
  if (!any) {
    return std::string();
  }

  uint32_t n = 0;
  uint32_t lastUp = 0;
  uint32_t lastUtc = 0;
  std::string lastKind;
  for (const RecordView& r : recs) {
    if (r.boot != prevBoot) {
      continue;
    }
    ++n;
    lastUp = r.uptimeMs;
    // Prefer the MEASUREMENT UTC; a LAST-KNOWN event UTC is not an event time,
    // so it is not presented as one here.
    if (r.measUtcEpoch != 0) {
      lastUtc = r.measUtcEpoch;
    } else if (r.utcEpoch != 0 && !r.utcLastKnown()) {
      lastUtc = r.utcEpoch;
    }
    lastKind = kindText(r.kind);
  }

  char buf[192];
  std::snprintf(buf, sizeof(buf),
                "previous boot %lu: %lu event(s) kept, last up=%lu ms, "
                "last utc=%lu, last kind %s",
                static_cast<unsigned long>(prevBoot),
                static_cast<unsigned long>(n),
                static_cast<unsigned long>(lastUp),
                static_cast<unsigned long>(lastUtc), lastKind.c_str());
  return std::string(buf);
}

}  // namespace eventlog
