// ---------------------------------------------------------------------------
// Hardware-free tests for the PERSISTENT EVENT LOG (src/event_log.*).
//
// Run with:  pio test -e native
//
// These cover exactly the durability/read semantics the log exists for:
//   * record version + sequence + integrity (CRC) round trip;
//   * PREVIOUS-boot vs CURRENT-boot separation;
//   * a FIXED-capacity ring that overwrites the OLDEST record;
//   * coalescing of repeated events into ONE summary with min/max metric;
//   * monotonic time preserved when UTC is absent (no fabricated date);
//   * a torn/corrupt record never destroys the older, intact records;
//   * a storage failure is counted and ignored (never stops the caller);
//   * reading NEVER erases and NEVER writes;
//   * the encoded record stays within the fixed byte budget.
//
// A small in-memory FakeStore stands in for NVS and can fail writes/reads and
// TEAR a slot (a half-written record) on demand.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <string>
#include <vector>

#include "event_log.h"

// This Unity build has no TEST_ASSERT_EQUAL_size_t; map it to the UINT32 form.
#ifndef TEST_ASSERT_EQUAL_size_t
#define TEST_ASSERT_EQUAL_size_t(expected, actual) \
  TEST_ASSERT_EQUAL_UINT32((uint32_t)(expected), (uint32_t)(actual))
#endif

namespace {

class FakeStore : public eventlog::Store {
 public:
  explicit FakeStore(uint16_t cap)
      : cap_(cap), slot_(cap), present_(cap, false), errorSlot_(cap, false) {}

  uint16_t capacity() const override { return cap_; }

  eventlog::ReadResult read(uint16_t s, std::string& out) override {
    ++reads_;
    if (s >= cap_ || failReads_ || errorSlot_[s]) {
      return eventlog::ReadResult::Error;
    }
    if (!present_[s] || slot_[s].empty()) {
      // Mirror the DEVICE store: a present but ZERO-LENGTH value is "empty".
      return eventlog::ReadResult::Empty;
    }
    out = slot_[s];
    return eventlog::ReadResult::Ok;
  }

  bool write(uint16_t s, const std::string& data) override {
    ++writeCalls_;
    if (failWrites_ || s >= cap_) {
      return false;
    }
    slot_[s] = data;
    present_[s] = true;
    ++writesOk_;
    return true;
  }

  void setFailWrites(bool f) { failWrites_ = f; }
  void setFailReads(bool f) { failReads_ = f; }
  // Inject an arbitrary (possibly corrupt/blank) value into a slot.
  void setSlot(uint16_t s, const std::string& d) {
    if (s < cap_) {
      slot_[s] = d;
      present_[s] = true;
    }
  }
  // Make ONE slot read as a STORAGE ERROR (distinct from Empty/corrupt).
  void setErrorSlot(uint16_t s) {
    if (s < cap_) {
      errorSlot_[s] = true;
    }
  }
  // Simulate a HALF-written record: keep only the first half of the bytes.
  void tear(uint16_t s) {
    if (s < cap_ && present_[s]) {
      slot_[s].resize(slot_[s].size() / 2);
    }
  }

  uint32_t writeCalls() const { return writeCalls_; }
  uint32_t writesOk() const { return writesOk_; }
  uint32_t reads() const { return reads_; }
  uint16_t firstUsed() const {
    for (uint16_t i = 0; i < cap_; ++i) {
      if (present_[i] && !slot_[i].empty()) {
        return i;
      }
    }
    return 0;
  }

 private:
  uint16_t cap_;
  std::vector<std::string> slot_;
  std::vector<bool> present_;
  std::vector<bool> errorSlot_;
  bool failWrites_ = false;
  bool failReads_ = false;
  uint32_t writeCalls_ = 0;
  uint32_t writesOk_ = 0;
  uint32_t reads_ = 0;
};

// Injected clock: the millisecond clock is advanced EXPLICITLY by each test so
// the bounded minimum write gap is deterministic; micros() measures the write.
uint32_t g_ms = 0;
uint32_t g_us = 0;
uint32_t nowMs() { return g_ms; }
uint32_t nowUs() {
  g_us += 7;
  return g_us;
}

eventlog::Event makeEvent(eventlog::Kind k, uint32_t up, uint32_t utc, bool coal,
                          double metric, const char* detail) {
  eventlog::Event e;
  e.kind = k;
  e.uptimeMs = up;
  e.utcEpoch = utc;
  e.coalescable = coal;
  e.metric = metric;
  std::snprintf(e.detail, sizeof(e.detail), "%s", detail);
  return e;
}

size_t evCount(const std::vector<eventlog::RecordView>& r, eventlog::Kind k) {
  size_t n = 0;
  for (const auto& v : r) {
    if (v.kind == k) {
      ++n;
    }
  }
  return n;
}

// CRC-16/CCITT-FALSE, locally replicated ONLY to re-seal a record rewritten into its
// PRE-EXTENSION shape (the device's own helper is internal to event_log.cpp).
uint16_t crc16Local(const std::string& s) {
  uint16_t crc = 0xFFFF;
  for (unsigned char ch : s) {
    crc ^= static_cast<uint16_t>(ch) << 8;
    for (int b = 0; b < 8; ++b) {
      crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021)
                           : static_cast<uint16_t>(crc << 1);
    }
  }
  return crc;
}

// Rewrite an encoded record into the OLDER layout a pre-extension firmware wrote:
// the `|q=` tuple loses its LAST (8th) field and the CRC is re-sealed, so the record
// is intact and VALID but the per-field DOP status is genuinely absent.
std::string dropDopStatusField(const std::string& raw) {
  const size_t d = raw.find("|d=");
  if (d == std::string::npos) {
    return raw;
  }
  const size_t q = raw.rfind("|q=", d);
  if (q == std::string::npos) {
    return raw;
  }
  const std::string qsec = raw.substr(q, d - q);
  const size_t comma = qsec.rfind(',');
  if (comma == std::string::npos) {
    return raw;
  }
  std::string body = raw.substr(0, q) + qsec.substr(0, comma) + raw.substr(d);
  const size_t x = body.rfind("|x=");
  if (x == std::string::npos) {
    return raw;
  }
  body.resize(x);
  char buf[12];
  std::snprintf(buf, sizeof(buf), "|x=%04X", crc16Local(body));
  body += buf;
  return body;
}

}  // namespace

void setUp(void) {
  g_ms = 0;
  g_us = 0;
}
void tearDown(void) {}

// ===========================================================================
// Record round trip: version, sequence, boot, monotonic time, integrity.
// ===========================================================================
static void test_record_round_trip_and_integrity() {
  FakeStore store(eventlog::kCapacity);
  eventlog::Log log;
  g_ms = 1000;
  TEST_ASSERT_EQUAL_UINT16(0u, log.begin(store, nowMs, nowUs, 3));

  log.append(makeEvent(eventlog::Kind::Boot, 1234u, 0u, false, -1.0, "boot up"));
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(1u, recs.size());
  TEST_ASSERT_TRUE(recs[0].valid);
  TEST_ASSERT_EQUAL_UINT8(eventlog::kRecordVersion, recs[0].version);
  TEST_ASSERT_EQUAL_UINT32(0u, recs[0].seq);  // first record
  TEST_ASSERT_EQUAL_UINT32(3u, recs[0].boot);
  TEST_ASSERT_EQUAL_UINT32(1234u, recs[0].uptimeMs);
  TEST_ASSERT_EQUAL_UINT32(0u, recs[0].utcEpoch);  // UTC unknown, NOT fabricated
  TEST_ASSERT_EQUAL_INT((int)eventlog::Kind::Boot, (int)recs[0].kind);
  TEST_ASSERT_TRUE(recs[0].detail == "boot up");
  TEST_ASSERT_EQUAL_UINT32(1u, recs[0].count);
  TEST_ASSERT_TRUE(recs[0].raw.size() <= eventlog::kMaxRecordBytes);
}

// ===========================================================================
// A torn/corrupt record is skipped and the older, intact records survive.
// ===========================================================================
static void test_torn_last_record_keeps_the_older_records() {
  FakeStore store(8);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 1);
  log.append(makeEvent(eventlog::Kind::Stage, 10u, 0u, false, -1.0, "a"));
  g_ms += 1000;
  log.append(makeEvent(eventlog::Kind::Stage, 20u, 0u, false, -1.0, "b"));
  g_ms += 1000;
  log.append(makeEvent(eventlog::Kind::Stage, 30u, 0u, false, -1.0, "c"));
  TEST_ASSERT_EQUAL_UINT32(3u, store.writesOk());

  // The handler dies mid-write of the LAST record: only slot 2 is damaged.
  store.tear(2);

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(2u, recs.size());  // the torn newest is gone ...
  TEST_ASSERT_TRUE(recs[0].detail == "a");    // ... the older ones are intact
  TEST_ASSERT_TRUE(recs[1].detail == "b");

  // A fresh boot re-scans: it sees 2 valid records and continues at seq 2.
  eventlog::Log log2;
  TEST_ASSERT_EQUAL_UINT16(2u, log2.begin(store, nowMs, nowUs, 2));
  TEST_ASSERT_EQUAL_UINT32(2u, log2.nextSeq());
}

// ===========================================================================
// Sequence has NO gap when a write fails (the sequence is not consumed).
// ===========================================================================
static void test_sequence_has_no_gap_on_write_failure() {
  FakeStore store(8);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 1);
  log.append(makeEvent(eventlog::Kind::Stage, 1u, 0u, false, -1.0, "e0"));  // seq 0
  g_ms += 1000;

  store.setFailWrites(true);
  log.append(makeEvent(eventlog::Kind::Stage, 2u, 0u, false, -1.0, "e1"));  // FAILS
  g_ms += 1000;
  store.setFailWrites(false);

  log.append(makeEvent(eventlog::Kind::Stage, 3u, 0u, false, -1.0, "e2"));  // seq 1
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(2u, recs.size());
  TEST_ASSERT_EQUAL_UINT32(0u, recs[0].seq);
  TEST_ASSERT_EQUAL_UINT32(1u, recs[1].seq);  // NO gap: the failed seq was reused
  TEST_ASSERT_EQUAL_UINT32(1u, log.stats().writeErrors);
}

// ===========================================================================
// A FIXED-capacity ring overwrites the OLDEST record when it fills.
// ===========================================================================
static void test_ring_overwrites_the_oldest_record() {
  FakeStore store(4);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 1);
  for (int i = 0; i < 6; ++i) {
    char d[16];
    std::snprintf(d, sizeof(d), "r%d", i);
    log.append(makeEvent(eventlog::Kind::Stage, static_cast<uint32_t>(i), 0u,
                         false, -1.0, d));
    g_ms += 1000;
  }
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(4u, recs.size());   // capacity held
  TEST_ASSERT_EQUAL_UINT32(2u, recs[0].seq);   // the two oldest were overwritten
  TEST_ASSERT_EQUAL_UINT32(5u, recs[3].seq);
  TEST_ASSERT_EQUAL_UINT32(2u, log.stats().overwritten);
  for (const auto& v : recs) {
    TEST_ASSERT_TRUE(v.valid);  // every surviving record is still intact
  }
}

// ===========================================================================
// Repeated identical events COALESCE into ONE summary (bounded writes) with a
// repeat count and the min/max of the quality metric.
// ===========================================================================
static void test_coalescing_merges_repeats_and_caps_writes() {
  FakeStore store(8);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 1);
  for (int i = 0; i < 10; ++i) {
    double metric = 3.0;
    if (i == 2) metric = 5.0;
    if (i == 7) metric = 9.0;
    log.append(makeEvent(eventlog::Kind::GnssNoFix, static_cast<uint32_t>(i * 100),
                         0u, true, metric, "no-fix"));
    g_ms += 10;  // well inside the bounded minimum write gap
  }
  // Coalescable events are held as ONE pending summary: no flash write yet.
  TEST_ASSERT_EQUAL_UINT32(0u, log.stats().writes);

  log.flush();
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(1u, recs.size());
  TEST_ASSERT_EQUAL_UINT32(10u, recs[0].count);       // 10 repeats in ONE record
  TEST_ASSERT_EQUAL_UINT32(0u, recs[0].firstUptimeMs);  // the FIRST occurrence
  TEST_ASSERT_EQUAL_UINT32(900u, recs[0].uptimeMs);     // the LAST occurrence
  TEST_ASSERT_TRUE(recs[0].metricMin > 2.99 && recs[0].metricMin < 3.01);
  TEST_ASSERT_TRUE(recs[0].metricMax > 8.99 && recs[0].metricMax < 9.01);
  TEST_ASSERT_EQUAL_UINT32(1u, log.stats().writes);     // bounded to ONE write
  TEST_ASSERT_EQUAL_UINT32(9u, log.stats().coalesced);
}

// ===========================================================================
// PER-FIELD DOP STATUS on the EXISTING Quality record (no new record type):
// packed high nibble = PDOP, low nibble = HDOP; 0 unknown, 1 valid, 2 empty,
// 3 non-numeric, 4 not > 0, 5 > 50.
// ===========================================================================
static void test_quality_dop_status_round_trip_and_names() {
  FakeStore store(eventlog::kCapacity);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 9);

  eventlog::Event e =
      makeEvent(eventlog::Kind::Quality, 777u, 0u, false, -1.0, "dop-missing");
  e.diagFlags = eventlog::kDiagFixMode;
  e.diagFixMode = 3;
  e.diagParseStatus = 0;
  e.diagReason = 3;
  e.diagDopStatus = static_cast<uint8_t>((2u << 4) | 5u);  // PDOP empty, HDOP > 50
  log.append(e);

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(1u, recs.size());
  TEST_ASSERT_TRUE(recs[0].valid);
  TEST_ASSERT_EQUAL_UINT8(2u, recs[0].diagPdopStatus());
  TEST_ASSERT_EQUAL_UINT8(5u, recs[0].diagHdopStatus());
  TEST_ASSERT_EQUAL_UINT8(0x25u, recs[0].diagDopStatus);
  TEST_ASSERT_TRUE(recs[0].raw.size() <= eventlog::kMaxRecordBytes);

  // LOG_DUMP shows READABLE names, one per field (never a merged code).
  const std::string line = eventlog::formatRecord(recs[0], 9);
  TEST_ASSERT_TRUE(line.find("pdopst=empty") != std::string::npos);
  TEST_ASSERT_TRUE(line.find("hdopst=gt50") != std::string::npos);
  TEST_ASSERT_TRUE(std::string(eventlog::dopStatusText(1)) == "valid");
  TEST_ASSERT_TRUE(std::string(eventlog::dopStatusText(0)) == "unknown");
}

// A record written BEFORE the field existed (7-field `q=` tuple, intact CRC) must
// read back as UNKNOWN for BOTH fields -- "valid" is never inferred.
static void test_legacy_quality_record_without_dop_status_is_unknown() {
  FakeStore store(4);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 5);

  eventlog::Event e =
      makeEvent(eventlog::Kind::Quality, 500u, 0u, false, -1.0, "dop-missing");
  e.diagFlags = eventlog::kDiagFixMode | eventlog::kDiagSats;
  e.diagFixMode = 3;
  e.diagSats = 21;
  e.diagParseStatus = 0;
  e.diagReason = 3;
  e.diagDopStatus = 0x25u;  // the CURRENT format carries the field
  log.append(e);

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(1u, recs.size());
  const uint16_t slot = store.firstUsed();
  store.setSlot(slot, dropDopStatusField(recs[0].raw));

  std::vector<eventlog::RecordView> old;
  log.readAll(old);
  TEST_ASSERT_EQUAL_size_t(1u, old.size());
  TEST_ASSERT_TRUE(old[0].valid);  // the rewrite kept the record intact
  TEST_ASSERT_EQUAL_UINT8(0u, old[0].diagDopStatus);
  TEST_ASSERT_EQUAL_UINT8(0u, old[0].diagPdopStatus());
  TEST_ASSERT_EQUAL_UINT8(0u, old[0].diagHdopStatus());
  const std::string line = eventlog::formatRecord(old[0], 5);
  TEST_ASSERT_TRUE(line.find("pdopst=unknown") != std::string::npos);
  TEST_ASSERT_TRUE(line.find("hdopst=unknown") != std::string::npos);
  TEST_ASSERT_TRUE(line.find("st=valid") == std::string::npos);
}

// Coalescing REALLY compares the new field: identical detail/reason but a DIFFERENT
// PDOP/HDOP status pair must not be merged into one summary record.
static void test_quality_rejections_with_different_dop_status_do_not_coalesce() {
  FakeStore store(8);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 1);

  eventlog::Event a =
      makeEvent(eventlog::Kind::Quality, 10u, 0u, true, -1.0, "dop-missing");
  a.diagParseStatus = 0;
  a.diagReason = 3;
  a.diagDopStatus = 0x23u;  // PDOP empty, HDOP non-numeric
  eventlog::Event b = a;
  b.uptimeMs = 20u;
  b.diagDopStatus = 0x32u;  // PDOP non-numeric, HDOP empty
  eventlog::Event c = a;    // a TRUE repeat of `a`: this one MAY coalesce
  c.uptimeMs = 30u;

  log.append(a);
  g_ms += 10;
  log.append(b);
  g_ms += 10;
  log.append(c);
  g_ms += 10;
  log.flush();

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(2u, recs.size());  // a+c merged; b is its OWN record
  uint32_t merged = 0;
  for (const auto& r : recs) {
    if (r.count == 2u) {
      ++merged;
      TEST_ASSERT_EQUAL_UINT8(0x23u, r.diagDopStatus);
    }
  }
  TEST_ASSERT_EQUAL_UINT32(1u, merged);
}

// The EXTENDED record still respects the existing byte budget, even at the worst
// case (long detail + every diagnostic field + both DOP window bounds).
static void test_quality_record_with_dop_status_fits_the_byte_budget() {
  FakeStore store(4);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 2);

  eventlog::Event e = makeEvent(eventlog::Kind::Quality, 123456789u, 1792431118u,
                                false, -1.0, "x");
  for (int i = 0; i < static_cast<int>(eventlog::kMaxDetail) - 1; ++i) {
    e.detail[i] = 'b';
  }
  e.detail[eventlog::kMaxDetail - 1] = 0;
  e.diagFlags = 0x0Fu;
  e.diagFixMode = 3;
  e.diagSats = 99;
  e.diagHdop = 99.99;
  e.diagPdop = 99.99;
  e.diagParseStatus = 0;
  e.diagReason = 3;
  e.diagDopStatus = 0x55u;
  e.pdopMin = 99.99;
  e.pdopMax = 99.99;
  e.measUtcEpoch = 1792431118u;
  e.utcFlags = 3u;
  e.utcAgeMs = 600000u;
  e.stateKey = 2u;
  log.append(e);

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(1u, recs.size());
  TEST_ASSERT_TRUE(recs[0].raw.size() <= eventlog::kMaxRecordBytes);
  TEST_ASSERT_EQUAL_UINT8(0x55u, recs[0].diagDopStatus);
  TEST_ASSERT_EQUAL_UINT8(5u, recs[0].diagPdopStatus());
  TEST_ASSERT_EQUAL_UINT8(5u, recs[0].diagHdopStatus());
}

// ===========================================================================
// Monotonic time is preserved when UTC is absent; nothing is fabricated.
// ===========================================================================
static void test_monotonic_time_without_utc_is_preserved() {
  FakeStore store(8);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 7);
  log.append(makeEvent(eventlog::Kind::Movement, 4242u, 0u, false, -1.0, "moved"));

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(1u, recs.size());
  TEST_ASSERT_EQUAL_UINT32(4242u, recs[0].uptimeMs);
  TEST_ASSERT_EQUAL_UINT32(0u, recs[0].utcEpoch);  // never invented
}

// ===========================================================================
// A storage failure is counted and ignored; a later write succeeds again.
// ===========================================================================
static void test_storage_failure_is_counted_and_not_fatal() {
  FakeStore store(8);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 1);

  store.setFailWrites(true);
  log.append(makeEvent(eventlog::Kind::Stage, 1u, 0u, false, -1.0, "x"));
  g_ms += 1000;
  log.append(makeEvent(eventlog::Kind::Stage, 2u, 0u, false, -1.0, "y"));
  TEST_ASSERT_EQUAL_UINT32(2u, log.stats().writeErrors);

  store.setFailWrites(false);
  g_ms += 1000;
  log.append(makeEvent(eventlog::Kind::Stage, 3u, 0u, false, -1.0, "z"));
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(1u, recs.size());
  TEST_ASSERT_TRUE(recs[0].detail == "z");
  TEST_ASSERT_EQUAL_UINT32(0u, recs[0].seq);  // the failures consumed no sequence
}

// ===========================================================================
// Reading NEVER erases and NEVER writes.
// ===========================================================================
static void test_reading_never_erases_or_writes() {
  FakeStore store(eventlog::kCapacity);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 5);
  log.append(makeEvent(eventlog::Kind::Boot, 1u, 0u, false, -1.0, "b"));
  g_ms += 1000;
  log.append(makeEvent(eventlog::Kind::Stage, 2u, 0u, false, -1.0, "s"));

  const uint32_t callsBefore = store.writeCalls();
  const uint16_t countBefore = log.count();

  std::vector<eventlog::RecordView> recs;
  std::vector<std::string> lines;
  for (int i = 0; i < 3; ++i) {
    log.readAll(recs);
    log.exportLines(5, lines);
    (void)log.previousSessionSummary(5);
  }
  TEST_ASSERT_EQUAL_size_t(2u, recs.size());
  TEST_ASSERT_EQUAL_UINT32(callsBefore, store.writeCalls());  // no write happened
  TEST_ASSERT_EQUAL_UINT16(countBefore, log.count());         // nothing was erased
}

// ===========================================================================
// PREVIOUS boot and CURRENT boot are clearly separated.
// ===========================================================================
static void test_boot_separation_in_export_and_summary() {
  FakeStore store(eventlog::kCapacity);

  {
    eventlog::Log prev;
    g_ms = 1000;
    prev.begin(store, nowMs, nowUs, 1);
    prev.append(makeEvent(eventlog::Kind::Boot, 10u, 0u, false, -1.0, "prev-up"));
    g_ms += 1000;
    prev.append(makeEvent(eventlog::Kind::GnssNoFix, 20u, 0u, true, -1.0, "no-fix"));
    prev.flush();
  }

  eventlog::Log cur;
  g_ms += 1000;
  cur.begin(store, nowMs, nowUs, 2);
  cur.append(makeEvent(eventlog::Kind::Boot, 10u, 0u, false, -1.0, "cur-up"));

  std::vector<std::string> lines;
  cur.exportLines(2, lines);
  size_t curLines = 0;
  size_t prevLines = 0;
  for (const auto& l : lines) {
    if (l.rfind("[cur]", 0) == 0) ++curLines;
    if (l.rfind("[prev]", 0) == 0) ++prevLines;
  }
  TEST_ASSERT_EQUAL_size_t(1u, curLines);
  TEST_ASSERT_TRUE(prevLines >= 1u);

  const std::string summary = cur.previousSessionSummary(2);
  TEST_ASSERT_TRUE(summary.find("previous boot 1") != std::string::npos);
}

// ===========================================================================
// The encoded record always fits the fixed byte budget (detail is truncated).
// ===========================================================================
static void test_encoded_record_fits_the_byte_budget() {
  FakeStore store(8);
  eventlog::Log log;
  g_ms = 1000;
  log.begin(store, nowMs, nowUs, 0xFFFFFFFFu);
  std::string longDetail(200, 'D');  // far longer than kMaxDetail
  log.append(makeEvent(eventlog::Kind::Summary, 0xFFFFFFFFu, 0xFFFFFFFFu, false,
                       -1.0, longDetail.c_str()));
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_size_t(1u, recs.size());
  TEST_ASSERT_TRUE(recs[0].raw.size() <= eventlog::kMaxRecordBytes);
}

// ===========================================================================
// Kind names round-trip (the on-flash k= value).
// ===========================================================================
static void test_kind_text_round_trips() {
  const eventlog::Kind all[] = {
      eventlog::Kind::Boot,     eventlog::Kind::Reset,   eventlog::Kind::Policy,
      eventlog::Kind::GnssNoFix,eventlog::Kind::GnssFix, eventlog::Kind::Quality,
      eventlog::Kind::Movement, eventlog::Kind::Anchor,  eventlog::Kind::Sample,
      eventlog::Kind::Queue,    eventlog::Kind::Stage,   eventlog::Kind::Send,
      eventlog::Kind::Net,      eventlog::Kind::Tls,     eventlog::Kind::Desync,
      eventlog::Kind::Recovery, eventlog::Kind::Storage, eventlog::Kind::Summary,
  };
  for (eventlog::Kind k : all) {
    eventlog::Kind back = eventlog::Kind::Boot;
    TEST_ASSERT_TRUE(eventlog::kindFromText(eventlog::kindText(k), back));
    TEST_ASSERT_EQUAL_INT((int)k, (int)back);
  }
  eventlog::Kind dummy;
  TEST_ASSERT_FALSE(eventlog::kindFromText("NotAKind", dummy));
}

// ===========================================================================
// READ classification: a LOST key and a BLANK value read as EMPTY, wrong bytes
// as CORRUPT (skipped), and a storage failure as an ERROR -- told APART.
// ===========================================================================
static void test_read_distinguishes_empty_corrupt_and_error() {
  FakeStore store(8);
  eventlog::Log log;
  g_ms = 0;
  log.begin(store, nowMs, nowUs, 1);
  log.append(makeEvent(eventlog::Kind::Stage, 10u, 0u, false, -1.0, "a"));
  g_ms += 1000;
  log.append(makeEvent(eventlog::Kind::Stage, 20u, 0u, false, -1.0, "b"));

  store.setSlot(2, "v1|s=9|b=1|u=0|t=0|k=Stage|c=1|f=0|mn=-1|mx=-1|d=zz|x=0000");
  store.setSlot(3, "");   // present but ZERO LENGTH -> Empty
  store.setErrorSlot(4);  // a REAL storage error

  const uint32_t wBefore = store.writeCalls();
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL(2u, (unsigned)recs.size());  // only the two valid records
  TEST_ASSERT_TRUE(recs[0].detail == "a");
  TEST_ASSERT_TRUE(recs[1].detail == "b");
  TEST_ASSERT_TRUE(log.stats().corruptSkipped >= 1u);
  TEST_ASSERT_TRUE(log.stats().readErrors >= 1u);
  TEST_ASSERT_EQUAL_UINT32(wBefore, store.writeCalls());  // reading wrote nothing

  // The NEXT boot re-scans the SAME store: only the two valid records remain.
  eventlog::Log log2;
  TEST_ASSERT_EQUAL_UINT16(2u, log2.begin(store, nowMs, nowUs, 2));
  TEST_ASSERT_EQUAL_UINT32(2u, log2.nextSeq());
}

// ===========================================================================
// WRITE BUDGET (1): repeated GNSS/AT stage events every cycle must NOT produce a
// flash write per cycle -- the ALTERNATING kinds are held in the pool.
// ===========================================================================
static void test_alternating_repeats_do_not_write_per_cycle() {
  FakeStore store(40);
  eventlog::Log log;
  g_ms = 0;
  log.begin(store, nowMs, nowUs, 1);
  for (int i = 0; i < 100; ++i) {  // 100 cycles, two alternating coalescable keys
    log.append(makeEvent(eventlog::Kind::GnssNoFix, static_cast<uint32_t>(i), 0u,
                         true, 4.0, "no-fix"));
    log.append(makeEvent(eventlog::Kind::Stage, static_cast<uint32_t>(i), 0u, true,
                         20.0, "gnss_acquire"));
    g_ms += 1000;
  }
  TEST_ASSERT_EQUAL_UINT32(0u, log.stats().writes);  // NOTHING written yet
  TEST_ASSERT_EQUAL_UINT32(0u, store.writeCalls());
  log.flush();
  TEST_ASSERT_EQUAL_UINT32(2u, log.stats().writes);  // ONE record per distinct key
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL(2u, (unsigned)recs.size());
  for (const auto& r : recs) {
    TEST_ASSERT_EQUAL_UINT32(100u, r.count);  // the FULL repeat count is kept
  }
}

// ===========================================================================
// WRITE BUDGET (2): the SPARSE summary bounds the steady write rate, so the
// fixed ring covers HOURS, not minutes, at the current event frequency.
// ===========================================================================
static void test_sparse_summary_bounds_the_steady_write_rate() {
  FakeStore store(40);
  eventlog::Log log;
  g_ms = 0;
  log.begin(store, nowMs, nowUs, 1);
  const uint32_t cycleMs = 25000;    // one no-fix cycle ~25 s
  const uint32_t summaryMs = 900000; // 15 min
  uint32_t sinceSummary = 0;
  for (int i = 0; i < 240; ++i) {    // 240 * 25 s = 100 min of tracking
    log.append(makeEvent(eventlog::Kind::GnssNoFix, g_ms, 0u, true, 4.0, "no-fix"));
    log.append(makeEvent(eventlog::Kind::Stage, g_ms, 0u, true, 20.0,
                         "gnss_acquire"));
    sinceSummary += cycleMs;
    g_ms += cycleMs;
    if (sinceSummary >= summaryMs) {
      sinceSummary = 0;
      log.append(makeEvent(eventlog::Kind::Summary, g_ms, 0u, false, -1.0, "ticks"));
    }
  }
  log.flush();
  // Far below one write per cycle (~480 would be the naive count).
  TEST_ASSERT_TRUE(log.stats().writes <= 24u);
  TEST_ASSERT_TRUE(log.stats().writes >= 5u);
  const double writesPerMin = log.stats().writes / 100.0;
  TEST_ASSERT_TRUE(writesPerMin < 0.3);
}

// ===========================================================================
// REPLAY of the OBSERVED 2-hour device stream (see the 11:29:25 LOG_DUMP): the
// SAME no-fix/acquire state repeated every 25 s cycle, with IMPORTANT records
// near the START (Boot, an accepted GnssFix, a Send HTTP 200, a Desync + a
// Recovery). The log OWNS a sparse cadence, so the repeats do NOT write per cycle
// (the observed ~581 writes/2 h defect is gone). This MEASURES total and per-class
// writes, proves the important records survive, and reports the summary coverage
// and the worst-case RAM-only loss.
// ===========================================================================
static void test_replay_sparse_writes_and_important_records_survive() {
  FakeStore store(eventlog::kCapacity);
  eventlog::Log log;
  g_ms = 0;
  g_us = 0;
  eventlog::Log::Options o;
  o.minWriteGapMs = 250;
  o.summaryIntervalMs = 900000;  // 15 min sparse cadence
  o.summaryIntervalEnabled = true;
  log.setOptions(o);
  log.begin(store, nowMs, nowUs, 42);

  auto ev = [](eventlog::Kind k, uint32_t up, uint8_t sk, bool coal,
               const char* d) {
    eventlog::Event e = makeEvent(k, up, 0u, coal, -1.0, d);
    e.stateKey = sk;
    return e;
  };

  // IMPORTANT transitions up front: they use the SEPARATE, immediate rule.
  log.append(ev(eventlog::Kind::Boot, 1000u, 0, false, "boot"));
  log.append(ev(eventlog::Kind::GnssFix, 2000u, 0, false, "fix"));
  log.append(ev(eventlog::Kind::Send, 3000u, 0, false, "http=200 accepted"));
  log.append(ev(eventlog::Kind::Desync, 3500u, 0, false, "AT desync"));
  log.append(ev(eventlog::Kind::Recovery, 4000u, 0, false, "desync_reverified"));

  // 288 cycles x 25 s = 2 h of the SAME repetitive state (key 1). NO explicit
  // flush(): only the sparse cadence persists the summaries.
  const uint32_t cycleMs = 25000u;
  const int cycles = 288;
  for (int i = 0; i < cycles; ++i) {
    const uint32_t up = 5000u + static_cast<uint32_t>(i) * cycleMs;
    g_ms = up;  // the monotonic clock IS the recorded uptime
    log.append(ev(eventlog::Kind::GnssNoFix, up, 1, true, "no-fix"));
    log.append(ev(eventlog::Kind::Stage, up, 1, true, "gnss_acquire"));
    log.tick();  // the per-cycle sparse hook (NOT a per-cycle flush)
  }
  log.flush();  // clean shutdown

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  const eventlog::Stats& s = log.stats();

  // (1) WRITE COUNTS, total and per class.
  const uint32_t summaryClassWrites = s.writes - s.criticalWrites - s.eventWrites;
  static char diag[160];
  std::snprintf(diag, sizeof(diag),
                "w=%u c=%u e=%u sum=%u ov=%u dropped=%u pend=%u",
                (unsigned)s.writes, (unsigned)s.criticalWrites,
                (unsigned)s.eventWrites, (unsigned)summaryClassWrites,
                (unsigned)s.overwritten, (unsigned)s.summaryDropped,
                (unsigned)s.pendingEvictions);
  TEST_ASSERT_EQUAL_UINT32(5u, s.criticalWrites + s.eventWrites);  // the 5 up-front
  TEST_ASSERT_TRUE_MESSAGE(summaryClassWrites <= 40u, diag);  // SPARSE, not ~576
  TEST_ASSERT_TRUE(s.writes <= 45u);

  // (2) IMPORTANT records preserved.
  TEST_ASSERT_TRUE(evCount(recs, eventlog::Kind::Boot) >= 1u);
  TEST_ASSERT_TRUE(evCount(recs, eventlog::Kind::GnssFix) >= 1u);
  TEST_ASSERT_TRUE(evCount(recs, eventlog::Kind::Send) >= 1u);
  TEST_ASSERT_TRUE(evCount(recs, eventlog::Kind::Desync) >= 1u);
  TEST_ASSERT_TRUE(evCount(recs, eventlog::Kind::Recovery) >= 1u);
  TEST_ASSERT_EQUAL_UINT32(0u, s.criticalEvicted);  // nothing important pushed out

  // (3) SUMMARY TIME COVERAGE + (4) the worst-case RAM-only loss.
  uint32_t maxWindowMs = 0;
  uint32_t minFirst = 0xFFFFFFFFu;
  uint32_t maxLast = 0;
  int nfRecords = 0;
  for (const auto& r : recs) {
    if (r.kind != eventlog::Kind::GnssNoFix) {
      continue;
    }
    ++nfRecords;
    const uint32_t win = r.uptimeMs - r.firstUptimeMs;
    if (win > maxWindowMs) {
      maxWindowMs = win;
    }
    if (r.firstUptimeMs < minFirst) {
      minFirst = r.firstUptimeMs;
    }
    if (r.uptimeMs > maxLast) {
      maxLast = r.uptimeMs;
    }
  }
  TEST_ASSERT_TRUE(nfRecords >= 6 && nfRecords <= 12);  // ~2 h / 15 min
  TEST_ASSERT_TRUE(maxWindowMs <= o.summaryIntervalMs);  // each window <= cadence
  TEST_ASSERT_TRUE(minFirst <= 5000u + cycleMs);         // coverage starts at t0
  // The summaries cover the WHOLE ~2 h span (measured, not assumed).
  TEST_ASSERT_TRUE((maxLast - minFirst) >= 2u * 3600u * 1000u - 2u * cycleMs);
  // RAM-ONLY LOSS (a TARGET, NOT a guarantee): with a timely tick() and successful
  // stores the OLDEST pending window stays <= summaryIntervalMs, so a sudden power
  // cut loses at most that much. A failed WRITE or a stalled loop WIDENS the real
  // bound -- which is why writeErrors / dropped / oldestPendingAgeMs are exposed.
  TEST_ASSERT_EQUAL_UINT32(o.summaryIntervalMs, log.options().summaryIntervalMs);
  TEST_ASSERT_TRUE(log.oldestPendingAgeMs() <= o.summaryIntervalMs);  // post-flush
  TEST_ASSERT_EQUAL_UINT32(0u, log.stats().writeErrors);  // successful stores here
  TEST_ASSERT_EQUAL_UINT32(0u, log.stats().dropped);      // and no dropped record

  // (5) The summary class only ever recycled its OWN slots.
  TEST_ASSERT_EQUAL_UINT32(0u, s.eventEvicted);
}

// ===========================================================================
// OVERFLOW PRIORITY when the Event and Critical classes ALSO fill: which record
// is evicted. A low-priority newcomer may NEVER overwrite a more important record:
// when NO allowed (same-or-lower priority) victim exists the incoming record is
// DROPPED (counted). Within a class the OLDEST is replaced, so NO record is
// protected indefinitely.
// ===========================================================================
static void test_overflow_priority_when_other_classes_fill() {
  // (a) Event vs Event: a later Event evicts an older Event (same class, oldest
  //     replaced); the Critical Boot is NEVER evicted by an Event.
  {
    FakeStore store(8);  // criticalReserve = 1, eventReserve = 2
    eventlog::Log log;
    g_ms = 0;
    g_us = 0;
    log.begin(store, nowMs, nowUs, 1);
    log.append(makeEvent(eventlog::Kind::Boot, 1000u, 0u, false, -1.0, "boot"));
    for (int i = 0; i < 9; ++i) {
      g_ms += 1000;
      char d[16];
      std::snprintf(d, sizeof(d), "fix%d", i);
      log.append(makeEvent(eventlog::Kind::GnssFix,
                           static_cast<uint32_t>(2000 + i), 0u, false, -1.0, d));
    }
    std::vector<eventlog::RecordView> recs;
    log.readAll(recs);
    TEST_ASSERT_EQUAL_UINT32(0u, log.stats().criticalEvicted);  // Boot never lost
    TEST_ASSERT_TRUE(log.stats().eventEvicted >= 1u);           // Events recycle
    TEST_ASSERT_TRUE(evCount(recs, eventlog::Kind::Boot) >= 1u);
  }

  // (b) Critical vs Critical: a later Critical evicts an older Critical -- no class
  //     is protected forever.
  {
    FakeStore store(4);  // criticalReserve = 1
    eventlog::Log log;
    g_ms = 0;
    g_us = 0;
    log.begin(store, nowMs, nowUs, 1);
    for (int i = 0; i < 6; ++i) {
      g_ms += 1000;
      log.append(makeEvent(eventlog::Kind::Recovery,
                           static_cast<uint32_t>(1000 + i), 0u, false, -1.0, "rec"));
    }
    TEST_ASSERT_TRUE(log.stats().criticalEvicted >= 1u);
  }

  // (c) A lower-priority SUMMARY newcomer CANNOT overwrite a Critical: with the
  //     ring full of Criticals and no Summary present, the summary is DROPPED.
  {
    FakeStore store(4);
    eventlog::Log log;
    g_ms = 0;
    g_us = 0;
    log.begin(store, nowMs, nowUs, 1);
    for (int i = 0; i < 4; ++i) {
      g_ms += 1000;
      log.append(makeEvent(eventlog::Kind::Boot, static_cast<uint32_t>(1000 + i), 0u,
                           false, -1.0, "boot"));
    }
    g_ms += 1000;
    log.append(makeEvent(eventlog::Kind::Stage, 9000u, 0u, false, -1.0, "s"));
    std::vector<eventlog::RecordView> recs;
    log.readAll(recs);
    TEST_ASSERT_EQUAL_UINT32(0u, log.stats().criticalEvicted);  // NEVER
    TEST_ASSERT_EQUAL_UINT32(0u, log.stats().summaryEvicted);   // nothing to recycle
    TEST_ASSERT_EQUAL_UINT32(1u, log.stats().dropped);          // the summary DROPPED
    TEST_ASSERT_EQUAL_UINT32(4u, (unsigned)evCount(recs, eventlog::Kind::Boot));
  }

  // (d) Strict priority BOTH ways: a Summary flood never evicts an Event, an Event
  //     flood never evicts a Critical, and a Summary with no Summary slot is DROPPED.
  {
    FakeStore store(8);
    eventlog::Log log;
    g_ms = 0;
    g_us = 0;
    log.begin(store, nowMs, nowUs, 1);
    log.append(makeEvent(eventlog::Kind::Boot, 500u, 0u, false, -1.0, "boot"));
    g_ms += 1000;
    log.append(makeEvent(eventlog::Kind::GnssFix, 600u, 0u, false, -1.0, "fix"));
    for (int i = 0; i < 20; ++i) {  // SUMMARY flood
      g_ms += 1000;
      char d[16];
      std::snprintf(d, sizeof(d), "s%d", i);
      log.append(makeEvent(eventlog::Kind::Stage, static_cast<uint32_t>(1000 + i),
                           0u, false, -1.0, d));
    }
    std::vector<eventlog::RecordView> recs;
    log.readAll(recs);
    TEST_ASSERT_EQUAL_UINT32(0u, log.stats().eventEvicted);     // Summary != Event
    TEST_ASSERT_EQUAL_UINT32(0u, log.stats().criticalEvicted);  // Summary != Critical
    TEST_ASSERT_TRUE(log.stats().summaryEvicted >= 1u);         // Summary recycles
    TEST_ASSERT_EQUAL_UINT32(1u, (unsigned)evCount(recs, eventlog::Kind::Boot));
    TEST_ASSERT_EQUAL_UINT32(1u, (unsigned)evCount(recs, eventlog::Kind::GnssFix));

    for (int i = 0; i < 20; ++i) {  // EVENT flood
      g_ms += 1000;
      log.append(makeEvent(eventlog::Kind::GnssFix, static_cast<uint32_t>(5000 + i),
                           0u, false, -1.0, "fix"));
    }
    recs.clear();
    log.readAll(recs);
    TEST_ASSERT_EQUAL_UINT32(0u, log.stats().criticalEvicted);  // Event != Critical
    TEST_ASSERT_TRUE(log.stats().eventEvicted >= 1u);           // Events recycle
    TEST_ASSERT_EQUAL_UINT32(1u, (unsigned)evCount(recs, eventlog::Kind::Boot));

    // Ring is now Boot + Events + the RESERVED Summary slot. A later Summary ROTATES
    // inside that reserve (the session summary is no longer starved) and NO Critical
    // is ever touched.
    const uint32_t droppedBefore = log.stats().dropped;
    g_ms += 1000;
    log.append(makeEvent(eventlog::Kind::Stage, 99000u, 0u, false, -1.0, "late"));
    TEST_ASSERT_EQUAL_UINT32(droppedBefore, log.stats().dropped);  // NOT dropped
    TEST_ASSERT_EQUAL_UINT32(0u, log.stats().criticalEvicted);
    recs.clear();
    log.readAll(recs);
    TEST_ASSERT_EQUAL_UINT32(1u, (unsigned)evCount(recs, eventlog::Kind::Boot));
  }
}

// REGRESSION: a ring ALREADY full of Critical+Event records (the observed device
// state: 17 Critical + 23 Event + 0 Summary) must NOT permanently starve the current
// session's Summary. The reserved Summary area is RECLAIMED from old Events (never
// from Criticals), and multi-boot accumulation must not consume it either.
static void test_summary_reserve_survives_critical_event_pressure() {
  FakeStore store(eventlog::kCapacity);  // the REAL ring size
  eventlog::Log log;
  g_ms = 0;
  g_us = 0;
  log.begin(store, nowMs, nowUs, 1);
  // Fill EXACTLY like the device: old Boot/Policy (Critical) + Events, 0 Summary.
  for (int b = 1; b <= 6; ++b) {
    g_ms += 1000;
    log.append(makeEvent(eventlog::Kind::Boot, static_cast<uint32_t>(b), 0u, false,
                         -1.0, "boot"));
    log.append(makeEvent(eventlog::Kind::Policy, static_cast<uint32_t>(b), 0u,
                         false, -1.0, "pol"));
  }
  for (int i = 0; i < 40; ++i) {
    g_ms += 1000;
    log.append(makeEvent(eventlog::Kind::Quality, static_cast<uint32_t>(1000 + i),
                         0u, false, -1.0, "q"));
  }
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL_UINT32(0u, (unsigned)evCount(recs, eventlog::Kind::Summary));
  const uint16_t R = eventlog::summaryReserve(eventlog::kCapacity);
  TEST_ASSERT_TRUE(R >= 1u);

  const uint32_t droppedBefore = log.stats().dropped;
  for (uint16_t i = 0; i < static_cast<uint16_t>(R + 2u); ++i) {
    g_ms += 1000;
    log.append(makeEvent(eventlog::Kind::Summary, static_cast<uint32_t>(9000 + i),
                         0u, false, -1.0, "sparse"));
  }
  recs.clear();
  log.readAll(recs);
  TEST_ASSERT_TRUE_MESSAGE(
      evCount(recs, eventlog::Kind::Summary) >= 1u,
      "the session summary was STARVED by old Critical/Event records");
  TEST_ASSERT_TRUE(evCount(recs, eventlog::Kind::Summary) <= R);  // bounded
  TEST_ASSERT_EQUAL_UINT32(0u, log.stats().criticalEvicted);      // Boot/Policy sacred
  TEST_ASSERT_EQUAL_UINT32(droppedBefore, log.stats().dropped);   // nothing dropped

  // MORE boots (Critical) must NOT consume the reserve.
  for (int b = 7; b <= 12; ++b) {
    g_ms += 1000;
    log.append(makeEvent(eventlog::Kind::Boot, static_cast<uint32_t>(b), 0u, false,
                         -1.0, "boot"));
    log.append(makeEvent(eventlog::Kind::Policy, static_cast<uint32_t>(b), 0u,
                         false, -1.0, "pol"));
  }
  recs.clear();
  log.readAll(recs);
  TEST_ASSERT_TRUE_MESSAGE(evCount(recs, eventlog::Kind::Summary) >= 1u,
                           "multi-boot accumulation consumed the Summary reserve");
  TEST_ASSERT_TRUE(evCount(recs, eventlog::Kind::Summary) <= R);
  TEST_ASSERT_EQUAL_UINT32(0u, log.stats().criticalEvicted);

  // The sparse SUMMARY now carries its OWN health (dropped / writeErrors /
  // oldestPendingAgeMs). It must FIT the byte budget and be VISIBLE in the shared
  // LOG_DUMP formatter -- with NO new record type.
  {
    FakeStore s2(8);
    eventlog::Log l2;
    g_ms = 1000;
    l2.begin(s2, nowMs, nowUs, 3);
    // The SAME shape the tracker emits, with worst-realistic counters.
    const char* det =
        "good=9999 fair=9999 rej=9999 q=48 sent=9999 dr=9999 we=9 pa=59999";
    l2.append(makeEvent(eventlog::Kind::Summary, 5000u, 0u, false, -1.0, det));
    std::vector<eventlog::RecordView> rr;
    l2.readAll(rr);
    TEST_ASSERT_EQUAL_size_t(1u, rr.size());
    TEST_ASSERT_TRUE_MESSAGE(rr[0].raw.size() <= eventlog::kMaxRecordBytes,
                             "the summary record exceeded kMaxRecordBytes");
    TEST_ASSERT_TRUE(rr[0].detail.find("dr=") != std::string::npos);
    TEST_ASSERT_TRUE(rr[0].detail.find("we=") != std::string::npos);
    TEST_ASSERT_TRUE(rr[0].detail.find("pa=") != std::string::npos);
    const std::string line = eventlog::formatRecord(rr[0], 3);
    TEST_ASSERT_TRUE_MESSAGE(line.find("dr=") != std::string::npos,
                             "dropped is not visible in LOG_DUMP");
    TEST_ASSERT_TRUE(line.find("we=") != std::string::npos);
    TEST_ASSERT_TRUE(line.find("pa=") != std::string::npos);
  }
}

// ===========================================================================
// CONTINUATION vs NEW STATE: a flushed window resets, but the NEXT window of the
// SAME state is flagged as a CONTINUATION ("last-known-state" is kept SEPARATE
// from the pending window). A real transition ENDS the state, so the next window
// is a NEW episode.
// ===========================================================================
static void test_summary_continuation_vs_new_state() {
  FakeStore store(eventlog::kCapacity);
  eventlog::Log log;
  g_ms = 0;
  g_us = 0;
  eventlog::Log::Options o;
  o.summaryIntervalMs = 1000;  // short cadence: the test drives a few flushes
  log.setOptions(o);
  log.begin(store, nowMs, nowUs, 1);

  auto nf = [](uint32_t up) {
    eventlog::Event e =
        makeEvent(eventlog::Kind::GnssNoFix, up, 0u, true, 4.0, "no-fix");
    e.stateKey = 1;
    return e;
  };

  g_ms = 0;    log.append(nf(0));     // window A (key 1)
  g_ms = 1200; log.append(nf(1200));  // flushes A (cont=no), starts window B
  g_ms = 2400; log.append(nf(2400));  // flushes B (cont=YES: same state)
  g_ms = 3600; log.append(nf(3600));  // flushes C (cont=YES), starts window D
  // A real transition ENDS the repetitive state.
  // A Boot/Reset is CRITICAL: it BYPASSES the min-write gap, so it is written at
  // once and really ENDS the repetitive state (a non-critical transition appended
  // in the same call as a summary flush would be deferred by the gap).
  g_ms = 4800;
  log.append(makeEvent(eventlog::Kind::Boot, 4800u, 0u, false, -1.0, "reboot"));
  g_ms = 6000; log.append(nf(6000));  // window E (new episode)
  g_ms = 7200; log.append(nf(7200));  // flushes E (cont=no)
  log.flush();

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  std::vector<const eventlog::RecordView*> nfRecs;
  for (const auto& r : recs) {
    if (r.kind == eventlog::Kind::GnssNoFix) {
      nfRecs.push_back(&r);
    }
  }
  TEST_ASSERT_TRUE(nfRecs.size() >= 5u);
  TEST_ASSERT_FALSE(nfRecs[0]->summaryContinuation());  // first: a new state
  TEST_ASSERT_TRUE(nfRecs[1]->summaryContinuation());   // continues the same state
  TEST_ASSERT_TRUE(nfRecs[2]->summaryContinuation());
  // The FIRST window AFTER the real transition is a NEW episode (cont=no); the one
  // that follows IT continues (cont=yes).
  uint32_t bootSeq = 0;
  bool haveBoot = false;
  for (const auto& r : recs) {
    if (r.kind == eventlog::Kind::Boot) {
      bootSeq = r.seq;
      haveBoot = true;
      break;
    }
  }
  TEST_ASSERT_TRUE(haveBoot);
  const eventlog::RecordView* firstAfter = nullptr;
  const eventlog::RecordView* secondAfter = nullptr;
  for (const auto& r : recs) {
    if (r.kind == eventlog::Kind::GnssNoFix && r.seq > bootSeq) {
      if (firstAfter == nullptr) {
        firstAfter = &r;
      } else {
        secondAfter = &r;
        break;
      }
    }
  }
  TEST_ASSERT_TRUE(firstAfter != nullptr);
  TEST_ASSERT_FALSE(firstAfter->summaryContinuation());  // new episode after Boot
  TEST_ASSERT_TRUE(secondAfter != nullptr);
  TEST_ASSERT_TRUE(secondAfter->summaryContinuation());  // and it continues
}

// ===========================================================================
// BOUNDED COALESCE WINDOW: a successful flush RESETS the entry, so a summary's
// firstUp/lastUp/count describe THAT window only -- the start of history is never
// carried forward forever.
// ===========================================================================
static void test_coalesce_window_is_bounded_across_flushes() {
  FakeStore store(eventlog::kCapacity);
  eventlog::Log log;
  g_ms = 0;
  g_us = 0;
  log.begin(store, nowMs, nowUs, 1);

  for (int i = 1; i <= 5; ++i) {
    log.append(makeEvent(eventlog::Kind::GnssNoFix, static_cast<uint32_t>(i) * 10u,
                         0u, true, 4.0, "no-fix"));
  }
  log.flush();  // window 1
  for (int i = 10; i <= 12; ++i) {
    log.append(makeEvent(eventlog::Kind::GnssNoFix, static_cast<uint32_t>(i) * 10u,
                         0u, true, 4.0, "no-fix"));
  }
  log.flush();  // window 2

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL(2u, (unsigned)recs.size());
  TEST_ASSERT_EQUAL_UINT32(5u, recs[0].count);
  TEST_ASSERT_EQUAL_UINT32(10u, recs[0].firstUptimeMs);
  TEST_ASSERT_EQUAL_UINT32(50u, recs[0].uptimeMs);
  TEST_ASSERT_EQUAL_UINT32(3u, recs[1].count);
  TEST_ASSERT_EQUAL_UINT32(100u, recs[1].firstUptimeMs);  // NOT the original 10
  TEST_ASSERT_EQUAL_UINT32(120u, recs[1].uptimeMs);
}

// ===========================================================================
// UTC SEMANTICS: a LAST-KNOWN utc keeps its flag + AGE and is never presented as
// the event time; a PROJECTED utc is flagged; the MEASUREMENT utc is a SEPARATE
// field.
// ===========================================================================
static void test_utc_semantics_round_trip_and_export() {
  FakeStore store(eventlog::kCapacity);
  eventlog::Log log;
  g_ms = 1000;
  g_us = 0;
  log.begin(store, nowMs, nowUs, 7);

  eventlog::Event e =
      makeEvent(eventlog::Kind::GnssNoFix, 5000u, 1000u, false, -1.0, "no-fix");
  e.utcFlags = eventlog::kUtcLastKnown;
  e.utcAgeMs = 1234u;
  e.measUtcEpoch = 0u;
  log.append(e);

  g_ms += 1000;
  eventlog::Event p =
      makeEvent(eventlog::Kind::Send, 6000u, 2000u, false, -1.0, "http=200 accepted");
  p.utcFlags = eventlog::kUtcProjected;
  p.measUtcEpoch = 1500u;
  log.append(p);

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL(2u, (unsigned)recs.size());
  TEST_ASSERT_TRUE(recs[0].utcLastKnown());
  TEST_ASSERT_FALSE(recs[0].utcProjected());
  TEST_ASSERT_EQUAL_UINT32(1234u, recs[0].utcAgeMs);
  TEST_ASSERT_TRUE(recs[1].utcProjected());
  TEST_ASSERT_EQUAL_UINT32(2000u, recs[1].utcEpoch);
  TEST_ASSERT_EQUAL_UINT32(1500u, recs[1].measUtcEpoch);

  std::vector<std::string> lines;
  log.exportLines(7, lines);
  TEST_ASSERT_TRUE(lines[0].find("last-known age=1234ms") != std::string::npos);
  TEST_ASSERT_TRUE(lines[1].find("(projected)") != std::string::npos);
  TEST_ASSERT_TRUE(lines[1].find("mu=1500") != std::string::npos);
}

// ===========================================================================
// A pending summary is NOT lost when its write fails: it stays dirty and is
// retried on the next flush.
// ===========================================================================
static void test_pending_summary_survives_a_failed_flush() {
  FakeStore store(eventlog::kCapacity);
  eventlog::Log log;
  g_ms = 0;
  g_us = 0;
  log.begin(store, nowMs, nowUs, 1);
  for (int i = 0; i < 3; ++i) {
    log.append(makeEvent(eventlog::Kind::GnssNoFix,
                         static_cast<uint32_t>(i + 1) * 10u, 0u, true, 4.0,
                         "no-fix"));
  }
  store.setFailWrites(true);
  log.flush();  // FAILS: the entry stays pending
  TEST_ASSERT_EQUAL_UINT32(0u, log.stats().writes);
  store.setFailWrites(false);
  log.flush();  // retried: written, NOT lost
  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);
  TEST_ASSERT_EQUAL(1u, (unsigned)recs.size());
  TEST_ASSERT_EQUAL_UINT32(3u, recs[0].count);
}

// A ring saturated by PREVIOUS boots' Critical records (Boot + Policy per boot)
// must NOT silently drop THIS boot's Event records. The smallest acceptable
// relief: an Event newcomer may reclaim ONLY a Critical record that belongs to an
// OLDER boot. The CURRENT boot's Boot/Desync/Recovery stay protected, no extra
// write is made and nothing is erased from NVS.
static void test_old_boot_criticals_do_not_drop_current_events() {
  FakeStore store(eventlog::kCapacity);
  g_ms = 1000;
  g_us = 0;

  // Start from the DEVICE's real shape: 39 Critical (per-boot Boot + Policy of
  // PREVIOUS boots) + 1 Summary, i.e. a full ring with an EMPTY Event area.
  for (int b = 1; b <= 19; ++b) {  // 38 Critical records
    eventlog::Log older;
    older.begin(store, nowMs, nowUs, static_cast<uint32_t>(b));
    g_ms += 1000;
    older.append(makeEvent(eventlog::Kind::Boot, 2000u, 0u, false, -1.0, "rst=1"));
    g_ms += 1000;
    older.append(makeEvent(eventlog::Kind::Policy, 2000u, 0u, false, -1.0, "quality"));
  }
  {
    eventlog::Log older;  // boot 20 leaves ONE more Critical -> 39
    older.begin(store, nowMs, nowUs, 20u);
    g_ms += 1000;
    older.append(makeEvent(eventlog::Kind::Boot, 2000u, 0u, false, -1.0, "rst=1"));
    // ... and one Summary in the last free slot -> 39 Critical + 1 Summary.
    g_ms += 1000;
    older.append(makeEvent(eventlog::Kind::Summary, 3000u, 0u, true, 1.0, "win"));
    older.flush();
  }

  // The CURRENT boot keeps its own Critical records (these evict OLD Criticals).
  eventlog::Log log;
  const uint32_t curBoot = 26u;
  log.begin(store, nowMs, nowUs, curBoot);
  log.append(makeEvent(eventlog::Kind::Boot, 2000u, 0u, false, -1.0, "rst=1"));
  g_ms += 1000;
  log.append(makeEvent(eventlog::Kind::Desync, 5000u, 0u, false, -1.0, "at"));
  g_ms += 1000;

  // Now SIX distinct Events arrive. Each must become its OWN record: while the
  // Event reserve (capacity/4 = 10) is not full, an OLD boot's Critical is
  // reclaimed instead of overwriting the Event that arrived a second earlier.
  for (int i = 0; i < 6; ++i) {
    g_ms += 1000;
    log.append(makeEvent(eventlog::Kind::Send, 9000u + static_cast<uint32_t>(i),
                         0u, false, 4651.0 + i, "send"));  // unique uptime+metric
  }
  log.flush();

  std::vector<eventlog::RecordView> recs;
  log.readAll(recs);

  static char diag[192];
  std::snprintf(diag, sizeof(diag),
                "cap=%u n=%u w=%u ov=%u drop=%u ce=%u ee=%u se=%u send=%u de=%u bt=%u",
                (unsigned)store.capacity(), (unsigned)recs.size(),
                (unsigned)log.stats().writes, (unsigned)log.stats().overwritten,
                (unsigned)log.stats().dropped,
                (unsigned)log.stats().criticalEvicted,
                (unsigned)log.stats().eventEvicted,
                (unsigned)log.stats().summaryEvicted,
                (unsigned)evCount(recs, eventlog::Kind::Send),
                (unsigned)evCount(recs, eventlog::Kind::Desync),
                (unsigned)evCount(recs, eventlog::Kind::Boot));

  // (1) ALL SIX sends survive as separate records (reserve not full yet).
  TEST_ASSERT_EQUAL_UINT32_MESSAGE(6u, (unsigned)evCount(recs, eventlog::Kind::Send),
                                   diag);
  TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, log.stats().dropped, diag);
  TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, log.stats().eventEvicted, diag);  // no Event eaten
  // (2) The Summary reserve is untouched.
  TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, (unsigned)evCount(recs, eventlog::Kind::Summary),
                                   diag);
  // (3) Boot/Desync belong to THIS boot (26), never to an older one. An OLD boot's
  // Boot record (e.g. boot 20) must NOT be able to stand in for it.
  bool haveBoot26 = false;
  uint32_t desyncSeen = 0;
  for (size_t i = 0; i < recs.size(); ++i) {
    if (recs[i].kind == eventlog::Kind::Boot && recs[i].boot == 26u) {
      haveBoot26 = true;
    }
    if (recs[i].kind == eventlog::Kind::Desync) {
      desyncSeen = recs[i].boot;
    }
  }
  TEST_ASSERT_TRUE_MESSAGE(haveBoot26, diag);  // a boot==26 Boot record exists
  TEST_ASSERT_EQUAL_UINT32_MESSAGE(26u, desyncSeen, diag);  // current boot's Desync
  // (4) Old-boot Criticals were recycled, not the current boot's.
  TEST_ASSERT_TRUE_MESSAGE(log.stats().criticalEvicted >= 6u, diag);
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_record_round_trip_and_integrity);
  RUN_TEST(test_torn_last_record_keeps_the_older_records);
  RUN_TEST(test_sequence_has_no_gap_on_write_failure);
  RUN_TEST(test_ring_overwrites_the_oldest_record);
  RUN_TEST(test_coalescing_merges_repeats_and_caps_writes);
  RUN_TEST(test_quality_dop_status_round_trip_and_names);
  RUN_TEST(test_legacy_quality_record_without_dop_status_is_unknown);
  RUN_TEST(test_quality_rejections_with_different_dop_status_do_not_coalesce);
  RUN_TEST(test_quality_record_with_dop_status_fits_the_byte_budget);
  RUN_TEST(test_monotonic_time_without_utc_is_preserved);
  RUN_TEST(test_storage_failure_is_counted_and_not_fatal);
  RUN_TEST(test_reading_never_erases_or_writes);
  RUN_TEST(test_boot_separation_in_export_and_summary);
  RUN_TEST(test_encoded_record_fits_the_byte_budget);
  RUN_TEST(test_kind_text_round_trips);
  RUN_TEST(test_read_distinguishes_empty_corrupt_and_error);
  RUN_TEST(test_alternating_repeats_do_not_write_per_cycle);
  RUN_TEST(test_sparse_summary_bounds_the_steady_write_rate);
  RUN_TEST(test_replay_sparse_writes_and_important_records_survive);
  RUN_TEST(test_overflow_priority_when_other_classes_fill);
  RUN_TEST(test_summary_reserve_survives_critical_event_pressure);
  RUN_TEST(test_old_boot_criticals_do_not_drop_current_events);
  RUN_TEST(test_summary_continuation_vs_new_state);
  RUN_TEST(test_coalesce_window_is_bounded_across_flushes);
  RUN_TEST(test_utc_semantics_round_trip_and_export);
  RUN_TEST(test_pending_summary_survives_a_failed_flush);
  return UNITY_END();
}
