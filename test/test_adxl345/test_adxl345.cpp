// ---------------------------------------------------------------------------
// Hardware-free tests for the ADXL345 register core (src/adxl345.*).
//
// Run with:  pio test -e native
//
// The tests pin down the rules the independent sensor test must never break:
//   * only the documented addresses are probed and a device without DEVID 0xE5
//     is NEVER written to;
//   * the raw axis/scale conversion follows the datasheet convention;
//   * the configuration writes the documented registers AND reads them back;
//   * INT_ENABLE/INT_MAP are read from their OWN addresses (a burst read across
//     the reserved 0x29..0x2D gap would report a wrong value);
//   * a failing bus is REPORTED (never silently replaced by a default);
//   * reading INT_SOURCE is what identifies (and clears) an event.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cstdint>
#include <string>
#include <vector>

#include "adxl345.h"

namespace {

struct WriteOp {
  uint8_t reg;
  uint8_t value;
};

// A scripted register file: enough to drive the whole core without hardware.
class FakeBus : public adxl345::Bus {
 public:
  void setPresent(bool present) { _present = present; }
  void setDevId(uint8_t id) { _devId = id; }
  void setReg(uint8_t reg, uint8_t value) { _regs[reg] = value; }
  void failReads(bool fail) { _failRead = fail; }
  void failWrites(bool fail) { _failWrite = fail; }
  uint8_t reg(uint8_t r) const { return _regs[r]; }

  bool read(uint8_t /*addr*/, uint8_t reg, uint8_t* out, size_t len) override {
    if (!_present || _failWrite) {
      ++readErrors;
      return false;
    }
    for (size_t i = 0; i < len; ++i) {
      const uint8_t r = static_cast<uint8_t>(reg + i);
      out[i] = (r == adxl345::kRegDevId) ? _devId : _regs[r];
    }
    return true;
  }

  bool write(uint8_t /*addr*/, uint8_t reg, uint8_t value) override {
    if (!_present || _failWrite) {
      ++writeErrors;
      return false;
    }
    _regs[reg] = value;
    writes.push_back({reg, value});
    return true;
  }

  std::vector<WriteOp> writes;
  size_t readErrors = 0;
  size_t writeErrors = 0;

 private:
  uint8_t _regs[64] = {0};
  uint8_t _devId = adxl345::kDevIdExpected;
  bool _present = true;
  bool _failRead = false;
  bool _failWrite = false;
};

bool wrote(const FakeBus& bus, uint8_t reg, uint8_t value) {
  for (const WriteOp& w : bus.writes) {
    if (w.reg == reg && w.value == value) {
      return true;
    }
  }
  return false;
}

void assertNear(double expected, double actual) {
  TEST_ASSERT_TRUE((expected - actual) < 0.001 && (actual - expected) < 0.001);
}

}  // namespace

void setUp(void) {}
void tearDown(void) {}

// --- Probing ----------------------------------------------------------------
static void test_probe_reports_absent_wrong_device_and_match() {
  FakeBus bus;

  // No ACK at all -> NOT PRESENT (never "the wrong chip").
  bus.setPresent(false);
  adxl345::ProbeResult absent = adxl345::probeId(bus, adxl345::kAddrAltLow);
  TEST_ASSERT_EQUAL_INT((int)adxl345::IdCheck::NotPresent, (int)absent.check);
  TEST_ASSERT_FALSE(absent.idRead);

  // ACK with another ID -> WRONG DEVICE (and the ID is reported).
  bus.setPresent(true);
  bus.setDevId(0x00);
  adxl345::ProbeResult wrong = adxl345::probeId(bus, adxl345::kAddrAltHigh);
  TEST_ASSERT_EQUAL_INT((int)adxl345::IdCheck::WrongDevice, (int)wrong.check);
  TEST_ASSERT_TRUE(wrong.idRead);
  TEST_ASSERT_EQUAL_UINT8(0x00, wrong.devId);
  TEST_ASSERT_EQUAL_UINT8(adxl345::kAddrAltHigh, wrong.addr);

  // DEVID 0xE5 -> MATCH.
  bus.setDevId(adxl345::kDevIdExpected);
  adxl345::ProbeResult match = adxl345::probeId(bus, adxl345::kAddrAltLow);
  TEST_ASSERT_EQUAL_INT((int)adxl345::IdCheck::Match, (int)match.check);
  TEST_ASSERT_EQUAL_UINT8(adxl345::kDevIdExpected, match.devId);
}

// --- The ID gate ------------------------------------------------------------
static void test_no_register_is_written_without_the_expected_devid() {
  FakeBus bus;
  bus.setDevId(0x5A);  // some other device answers at this address

  adxl345::ActivityConfig cfg;
  const adxl345::ConfigResult cr =
      adxl345::configureActivityInactivity(bus, adxl345::kAddrAltLow, cfg);
  TEST_ASSERT_FALSE(cr.ok);
  TEST_ASSERT_TRUE(cr.reason.find("refused") != std::string::npos);
  TEST_ASSERT_TRUE(cr.reason.find("WRONG DEVICE") != std::string::npos);
  TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(bus.writes.size()));
  TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(bus.writeErrors));

  std::string reason;
  TEST_ASSERT_FALSE(
      adxl345::startMeasurement(bus, adxl345::kAddrAltLow, reason));
  TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(bus.writes.size()));
  TEST_ASSERT_TRUE(reason.find("refused") != std::string::npos);

  // A device that does not answer at all is refused the same way.
  FakeBus gone;
  gone.setPresent(false);
  const adxl345::ConfigResult cr2 =
      adxl345::configureActivityInactivity(gone, adxl345::kAddrAltHigh, cfg);
  TEST_ASSERT_FALSE(cr2.ok);
  TEST_ASSERT_TRUE(cr2.reason.find("NOT PRESENT") != std::string::npos);
  TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(gone.writes.size()));
}

// --- Datasheet conversion ---------------------------------------------------
static void test_raw_axis_and_scale_follow_the_datasheet_convention() {
  TEST_ASSERT_EQUAL_INT16(0, adxl345::decodeRawAxis(0x00, 0x00));
  TEST_ASSERT_EQUAL_INT16(256, adxl345::decodeRawAxis(0x00, 0x01));
  TEST_ASSERT_EQUAL_INT16(512, adxl345::decodeRawAxis(0x00, 0x02));
  // 0xFF00 must be NEGATIVE (-256): the pair is already two's-complement.
  TEST_ASSERT_EQUAL_INT16(-256, adxl345::decodeRawAxis(0x00, 0xFF));
  TEST_ASSERT_EQUAL_INT16(-1, adxl345::decodeRawAxis(0xFF, 0xFF));

  // The scale is the one implied by the configuration this core writes.
  assertNear(998.4, adxl345::rawToMilliG(256));
  assertNear(-3.9, adxl345::rawToMilliG(-1));
}

static void test_read_axes_decodes_all_three_axes_in_one_burst() {
  FakeBus bus;
  // 0x32..0x37: X = -256, Y = 0, Z = +256
  bus.setReg(adxl345::kRegDataX0 + 0, 0x00);
  bus.setReg(adxl345::kRegDataX0 + 1, 0xFF);
  bus.setReg(adxl345::kRegDataX0 + 2, 0x00);
  bus.setReg(adxl345::kRegDataX0 + 3, 0x00);
  bus.setReg(adxl345::kRegDataX0 + 4, 0x00);
  bus.setReg(adxl345::kRegDataX0 + 5, 0x01);

  adxl345::Axes a;
  TEST_ASSERT_TRUE(adxl345::readAxes(bus, adxl345::kAddrAltLow, a));
  TEST_ASSERT_TRUE(a.valid);
  TEST_ASSERT_EQUAL_INT16(-256, a.xRaw);
  TEST_ASSERT_EQUAL_INT16(0, a.yRaw);
  TEST_ASSERT_EQUAL_INT16(256, a.zRaw);
  assertNear(-998.4, a.xMilliG);
  assertNear(0.0, a.yMilliG);
  assertNear(998.4, a.zMilliG);
}

// --- Configuration ----------------------------------------------------------
static void test_configure_writes_the_documented_registers_and_reads_back() {
  FakeBus bus;  // DEVID 0xE5 by default
  adxl345::ActivityConfig cfg;
  const adxl345::ConfigResult cr =
      adxl345::configureActivityInactivity(bus, adxl345::kAddrAltHigh, cfg);

  TEST_ASSERT_TRUE(cr.ok);
  TEST_ASSERT_TRUE(cr.readBackOk);
  TEST_ASSERT_EQUAL_UINT8(adxl345::kDevIdExpected, cr.devId);

  // Every documented write happened, with the documented value.
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegBwRate, 0x0A));       // 100 Hz
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegDataFormat, 0x13));   // FULL_RES +-16 g
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegThreshAct, 0x10));    // 1.0 g
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegTimeAct, 0x05));
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegThreshInact, 0x04));
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegTimeInact, 0x0A));
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegActInactCtl, 0xF7));  // AC act / DC inact
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegIntMap, 0x00));       // both to INT1
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegIntEnable, 0x18));    // ACTIVITY|INACTIVITY

  // The READ-BACK values come from the registers' OWN addresses.
  TEST_ASSERT_EQUAL_UINT8(0xF7, cr.actInactCtl);
  TEST_ASSERT_EQUAL_UINT8(0x18, cr.intEnable);
  TEST_ASSERT_EQUAL_UINT8(0x00, cr.intMap);
  TEST_ASSERT_EQUAL_UINT8(0x13, cr.dataFormat);
  TEST_ASSERT_EQUAL_UINT8(0x0A, cr.bwRate);

  // Routing to INT1 means the two event bits are CLEAR in INT_MAP.
  TEST_ASSERT_EQUAL_UINT8(0u, cr.intMap & adxl345::kIntActivity);
  TEST_ASSERT_EQUAL_UINT8(0u, cr.intMap & adxl345::kIntInactivity);
}

static void test_measure_mode_is_confirmed_by_a_read_back() {
  FakeBus bus;
  adxl345::ActivityConfig cfg;
  (void)adxl345::configureActivityInactivity(bus, adxl345::kAddrAltLow, cfg);

  // The fake stores writes, so the MEASURE bit reads back: the call must
  // CONFIRM it instead of assuming it.
  std::string reason;
  TEST_ASSERT_TRUE(adxl345::startMeasurement(bus, adxl345::kAddrAltLow, reason));
  TEST_ASSERT_TRUE(wrote(bus, adxl345::kRegPowerCtl, adxl345::kPowerCtlMeasure));
  TEST_ASSERT_TRUE(reason.find("confirmed") != std::string::npos);
}

// --- Interrupt source -------------------------------------------------------
static void test_int_source_identifies_activity_and_inactivity() {
  FakeBus bus;
  bus.setReg(adxl345::kRegIntSource,
             static_cast<uint8_t>(adxl345::kIntActivity |
                                  adxl345::kIntInactivity));
  uint8_t src = 0;
  std::string reason;
  TEST_ASSERT_TRUE(adxl345::readIntSource(bus, adxl345::kAddrAltLow, src, reason));
  TEST_ASSERT_EQUAL_UINT8(0x18, src);
  TEST_ASSERT_TRUE((src & adxl345::kIntActivity) != 0);
  TEST_ASSERT_TRUE((src & adxl345::kIntInactivity) != 0);
  TEST_ASSERT_TRUE((src & adxl345::kIntDataReady) == 0);
  // The documented side effect is stated, never implied silently.
  TEST_ASSERT_TRUE(reason.find("CLEARS") != std::string::npos);
}

// --- Failure reporting ------------------------------------------------------
static void test_a_failing_bus_is_reported_and_never_guessed() {
  FakeBus bus;
  bus.failWrites(true);  // every transaction fails

  adxl345::ActivityConfig cfg;
  const adxl345::ConfigResult cr =
      adxl345::configureActivityInactivity(bus, adxl345::kAddrAltLow, cfg);
  TEST_ASSERT_FALSE(cr.ok);
  TEST_ASSERT_FALSE(cr.readBackOk);
  TEST_ASSERT_FALSE(cr.reason.empty());

  adxl345::Axes a;
  TEST_ASSERT_FALSE(adxl345::readAxes(bus, adxl345::kAddrAltLow, a));
  TEST_ASSERT_FALSE(a.valid);  // no stale/default values are handed out

  uint8_t src = 0;
  std::string reason;
  TEST_ASSERT_FALSE(
      adxl345::readIntSource(bus, adxl345::kAddrAltLow, src, reason));
  TEST_ASSERT_TRUE(reason.find("failed") != std::string::npos);
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_probe_reports_absent_wrong_device_and_match);
  RUN_TEST(test_no_register_is_written_without_the_expected_devid);
  RUN_TEST(test_raw_axis_and_scale_follow_the_datasheet_convention);
  RUN_TEST(test_read_axes_decodes_all_three_axes_in_one_burst);
  RUN_TEST(test_configure_writes_the_documented_registers_and_reads_back);
  RUN_TEST(test_measure_mode_is_confirmed_by_a_read_back);
  RUN_TEST(test_int_source_identifies_activity_and_inactivity);
  RUN_TEST(test_a_failing_bus_is_reported_and_never_guessed);
  return UNITY_END();
}
