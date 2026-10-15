#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// ---------------------------------------------------------------------------
// ADXL345 (HW-614 breakout) register core -- ARDUINO-FREE and host-testable.
//
// Scope: the INDEPENDENT sensor test only. Nothing here touches the modem, the
// network, the tracker or any board-level peripheral, so a sensor fault can
// never be confused with a modem/network fault.
//
// Safety rules encoded in this core (each one is a review requirement):
//   * the bus is injected through `Bus`, so the same logic runs against real
//     hardware (`Wire`) and against a scripted fake in the host tests;
//   * ONLY the two documented ADXL345 addresses (0x53 / 0x1D) are ever probed:
//     a full 0x00..0x7F sweep is deliberately NOT performed, because an unknown
//     device could be disturbed;
//   * NOTHING is written to a device whose DEVID is not 0xE5: every
//     configuration entry point re-checks the identity first and refuses
//     otherwise. An unknown chip at that address is reported, never configured;
//   * every access is bounded by the caller's own bus timeouts; this core never
//     loops, waits or retries by itself (no possibility of an endless wait).
//
// WHAT THIS CORE CANNOT PROVE (stated explicitly, never implied):
//   * an activity/inactivity INTERRUPT is an EVENT FLAG of the accelerometer. It
//     is NOT proof of a real displacement, of a travelled distance, of a route,
//     or of any position accuracy;
//   * the absolute scale/zero-g offset of the sensor is NOT verified on
//     hardware here: the scale used below is the one implied by the DATA_FORMAT
//     THIS core writes (documented in configure()), not a measured value;
//   * the HW-614 supply voltage, its level shifting and its I2C pull-ups are NOT
//     verified by this code and are NOT assumed. In particular this code makes
//     NO claim that an EXTERNAL pull-up resistor is required: whether the
//     module already carries the pull-ups must be read from the HW-614
//     documentation and measured on the part first.
// ---------------------------------------------------------------------------

namespace adxl345 {

// Documented 7-bit I2C addresses: ALT-ADDRESS (SDO) low -> 0x53, high -> 0x1D.
constexpr uint8_t kAddrAltLow = 0x53;
constexpr uint8_t kAddrAltHigh = 0x1D;

// Registers used by this test (ADXL345 datasheet).
constexpr uint8_t kRegDevId = 0x00;       // DEVID, read-only, always 0xE5
constexpr uint8_t kDevIdExpected = 0xE5;
constexpr uint8_t kRegThreshAct = 0x24;   // activity threshold (62.5 mg/LSB)
constexpr uint8_t kRegTimeAct = 0x25;     // activity time (samples at ODR)
constexpr uint8_t kRegThreshInact = 0x26; // inactivity threshold
constexpr uint8_t kRegTimeInact = 0x27;   // inactivity time (samples)
constexpr uint8_t kRegActInactCtl = 0x28; // coupling + per-axis enable
constexpr uint8_t kRegBwRate = 0x2C;      // data rate / low-power
constexpr uint8_t kRegPowerCtl = 0x2D;    // MEASURE bit
constexpr uint8_t kRegIntEnable = 0x2E;   // which events raise an interrupt
constexpr uint8_t kRegIntMap = 0x2F;      // 0 = INT1 pin, 1 = INT2 pin
constexpr uint8_t kRegIntSource = 0x30;   // read -> identifies AND clears
constexpr uint8_t kRegDataFormat = 0x31;  // resolution / range / polarity
constexpr uint8_t kRegDataX0 = 0x32;      // X0,X1,Y0,Y1,Z0,Z1 (auto-increment)

// INT_ENABLE / INT_MAP / INT_SOURCE bit map (datasheet).
constexpr uint8_t kIntOverrun = 0x01;
constexpr uint8_t kIntWatermark = 0x02;
constexpr uint8_t kIntFreeFall = 0x04;
constexpr uint8_t kIntInactivity = 0x08;
constexpr uint8_t kIntActivity = 0x10;
constexpr uint8_t kIntDoubleTap = 0x20;
constexpr uint8_t kIntSingleTap = 0x40;
constexpr uint8_t kIntDataReady = 0x80;

// POWER_CTL / DATA_FORMAT / ACT_INACT_CTL bits used here.
constexpr uint8_t kPowerCtlMeasure = 0x08;
constexpr uint8_t kDataFormatFullRes = 0x10;  // 13-bit, 3.9 mg/LSB
constexpr uint8_t kDataFormatRange16g = 0x03; // +-16 g
constexpr uint8_t kActAcCoupled = 0x80;       // ACTIVITY: AC (1) / DC (0)
constexpr uint8_t kInactDcCoupled = 0x00;     // INACTIVITY: DC (1) / AC (0)
constexpr uint8_t kActAllAxes = 0x70;         // ACT_X/Y/Z enables
constexpr uint8_t kInactAllAxes = 0x07;       // INACT_X/Y/Z enables

// 3.9 mg/LSB is the resolution implied by FULL_RES (kDataFormatFullRes) with the
// +-16 g range written by configure(). It is the config's OWN scale, not a
// measured calibration.
constexpr double kMilliGPerLsb = 3.9;

// Register transport. `read`/`write` return false on ANY failure (no ACK, bus
// error, timeout); this core then reports the failure instead of guessing.
class Bus {
 public:
  virtual ~Bus() {}
  virtual bool read(uint8_t addr, uint8_t reg, uint8_t* out, size_t len) = 0;
  virtual bool write(uint8_t addr, uint8_t reg, uint8_t value) = 0;
};

enum class IdCheck {
  NotPresent,   // the address did not answer at all
  WrongDevice,  // it answered, but DEVID != 0xE5
  Match,        // DEVID == 0xE5
};

struct ProbeResult {
  IdCheck check = IdCheck::NotPresent;
  uint8_t addr = 0;
  uint8_t devId = 0;
  bool idRead = false;  // the DEVID register itself was read successfully
};

const char* idCheckText(IdCheck check);

// A device's ID was CONFIRMED as an ADXL345, or it was not: an unknown chip is
// never configured afterwards.
ProbeResult probeId(Bus& bus, uint8_t addr);

// One 12/13-bit axis triple, as read from DATAX0..DATAZ1 (auto-increment).
struct Axes {
  bool valid = false;
  int16_t xRaw = 0;
  int16_t yRaw = 0;
  int16_t zRaw = 0;
  double xMilliG = 0.0;
  double yMilliG = 0.0;
  double zMilliG = 0.0;
};

// Datasheet convention: the two registers of an axis form a two's-complement
// value the device already sign-extends; the raw pair is therefore interpreted
// as a signed 16-bit number. Pure, so the host tests can pin it down.
int16_t decodeRawAxis(uint8_t low, uint8_t high);

// The scale of THIS configuration (see kMilliGPerLsb).
double rawToMilliG(int16_t raw);

// Reads all six data registers in ONE auto-increment burst and decodes them.
bool readAxes(Bus& bus, uint8_t addr, Axes& out);

struct ActivityConfig {
  uint8_t bwRate = 0x0A;         // 100 Hz output data rate (deterministic timing)
  uint8_t threshAct = 0x10;      // 0x10 x 62.5 mg = 1.0 g   (TEST default)
  uint8_t timeAct = 0x05;        // 5 samples at 100 Hz = 50 ms (TEST default)
  uint8_t threshInact = 0x04;    // 0.25 g                   (TEST default)
  uint8_t timeInact = 0x0A;      // 10 samples at 100 Hz = 100 ms (TEST default)
  bool activityToInt1 = true;    // INT_MAP: 0 = INT1 for ACTIVITY
  bool inactivityToInt1 = true;  // INT_MAP: 0 = INT1 for INACTIVITY
};

struct ConfigResult {
  bool ok = false;
  std::string reason;
  uint8_t devId = 0;
  // READ-BACK values (what the sensor actually holds after the writes): the
  // caller reports these instead of assuming the writes took effect.
  uint8_t actInactCtl = 0;
  uint8_t intEnable = 0;
  uint8_t intMap = 0;
  uint8_t powerCtl = 0;
  uint8_t dataFormat = 0;
  uint8_t bwRate = 0;
  bool readBackOk = false;
};

// Writes the measurement range/resolution, the output data rate, the
// activity/inactivity thresholds and the interrupt routing, then READS BACK the
// critical registers. Refuses (ok == false, nothing written) unless DEVID is
// 0xE5.
ConfigResult configureActivityInactivity(Bus& bus, uint8_t addr,
                                        const ActivityConfig& cfg);

// Puts the device in MEASURE mode (POWER_CTL). Refuses without a matching DEVID.
bool startMeasurement(Bus& bus, uint8_t addr, std::string& reason);

// Reads INT_SOURCE. Reading it both IDENTIFIES the event and CLEARS the
// interrupt latch (datasheet), so the main loop calls it once per event.
bool readIntSource(Bus& bus, uint8_t addr, uint8_t& source, std::string& reason);

}  // namespace adxl345
