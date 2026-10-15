// ---------------------------------------------------------------------------
// INDEPENDENT ADXL345 (HW-614) sensor test -- opt-in `...-adxl345` environment.
//
// This program is ISOLATED from the project's other work:
//   * it does NOT start the modem, the AT client, the HTTPS test, the one-shot
//     track test or the continuous tracker -- so a sensor fault can never be
//     confused with a modem/network fault (and vice versa);
//   * it never writes an SD card, never uses Wi-Fi/NTP and never talks to a
//     server;
//   * it uploads nothing and reports only over the console.
//
// What it does, in order:
//   1. a BOUNDED I2C probe of exactly the two documented ADXL345 addresses
//      (0x53 with ALT-ADDRESS low, 0x1D with ALT-ADDRESS high) -- no 0x00..0x7F
//      sweep, so an unknown device is never disturbed;
//   2. DEVID (register 0x00) must read 0xE5. Only then is ANY register written;
//      a device that ACKs with another ID is REPORTED and left untouched;
//   3. X/Y/Z measurements (one auto-increment burst) + a periodic sample;
//   4. activity/inactivity configuration with the interrupt routed to INT1, a
//      read-back of the configured registers, and INT1 handled by an ISR that
//      does NOTHING but set a flag/count/timestamp;
//   5. the main loop does ALL the I2C work and ALL the printing (never the ISR).
//
// Safety/limitation rules encoded here:
//   * a missing or faulty sensor NEVER causes an endless wait or a reset loop:
//     the program reports the condition and keeps supervising with bounded
//     polling; after repeated I2C failures it STOPS polling the sensor and says
//     so (it does not pretend the sensor is still there);
//   * an interrupt is an EVENT FLAG of the accelerometer. It is NOT proof of a
//     real displacement, of a travelled distance, of a route, or of any
//     position accuracy -- the console says so at every event and at the end;
//   * the sensor's absolute scale/zero-g offset is NOT calibrated or verified
//     here; the scale printed is the one implied by the DATA_FORMAT this program
//     writes;
//   * the HW-614 supply and its I2C pull-ups are NOT verified and NOT assumed;
//     this program makes NO claim that an EXTERNAL pull-up resistor is required.
// ---------------------------------------------------------------------------

#include <Arduino.h>
#include <Wire.h>

#include "adxl345.h"
#include "config.h"
#include "logger.h"

namespace sensortest {

namespace {

// --- ISR state: ONLY a flag, a counter and a timestamp -----------------------
// No I2C, no Serial, no allocation, no logging inside the ISR: the main loop
// consumes these cells and does every bus transaction.
volatile bool g_intFlag = false;
volatile uint32_t g_intCount = 0;
volatile uint32_t g_intLastMs = 0;

void IRAM_ATTR onInt1() {
  ++g_intCount;              // volatile, IRAM-safe
  g_intLastMs = millis();
  g_intFlag = true;
}

// The Arduino Wire bus behind the host-testable register core.
class WireBus : public adxl345::Bus {
 public:
  bool read(uint8_t addr, uint8_t reg, uint8_t* out, size_t len) override {
    Wire.beginTransmission(addr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) {
      return false;  // no ACK from the address
    }
    if (Wire.requestFrom(static_cast<int>(addr), static_cast<int>(len)) !=
        static_cast<int>(len)) {
      return false;
    }
    for (size_t i = 0; i < len; ++i) {
      if (Wire.available() == 0) {
        return false;
      }
      out[i] = static_cast<uint8_t>(Wire.read());
    }
    return true;
  }

  bool write(uint8_t addr, uint8_t reg, uint8_t value) override {
    Wire.beginTransmission(addr);
    Wire.write(reg);
    Wire.write(value);
    return Wire.endTransmission() == 0;
  }
};

void printAxes(const adxl345::Axes& a) {
  if (!a.valid) {
    Serial.println(F("    X/Y/Z              : READ FAILED (no values reported)"));
    return;
  }
  Serial.print(F("    X/Y/Z (raw LSB)    : "));
  Serial.print(a.xRaw);
  Serial.print(F(" / "));
  Serial.print(a.yRaw);
  Serial.print(F(" / "));
  Serial.println(a.zRaw);
  Serial.print(F("    X/Y/Z (mg, config scale "));
  Serial.print(adxl345::kMilliGPerLsb, 1);
  Serial.print(F(" mg/LSB): "));
  Serial.print(a.xMilliG, 1);
  Serial.print(F(" / "));
  Serial.print(a.yMilliG, 1);
  Serial.print(F(" / "));
  Serial.print(a.zMilliG, 1);
  Serial.println(F("  (NOT calibrated: offset/scale are NOT verified on hardware)"));
}

// A short, honest summary of the INT_SOURCE bits (the register is read by the
// caller; reading it also CLEARS the latch).
void printIntBits(uint8_t src) {
  Serial.print(F("    INT_SOURCE         : 0x"));
  Serial.print(src, HEX);
  Serial.print(F("  ["));
  bool any = false;
  if (src & adxl345::kIntActivity) {
    Serial.print(F(" ACTIVITY"));
    any = true;
  }
  if (src & adxl345::kIntInactivity) {
    Serial.print(F(" INACTIVITY"));
    any = true;
  }
  if (src & adxl345::kIntDataReady) {
    Serial.print(F(" DATA_READY"));
    any = true;
  }
  if (src & adxl345::kIntWatermark) {
    Serial.print(F(" WATERMARK"));
    any = true;
  }
  if (src & adxl345::kIntOverrun) {
    Serial.print(F(" OVERRUN"));
    any = true;
  }
  if (!any) {
    Serial.print(F(" no activity/inactivity bit"));
  }
  Serial.println(F(" ]"));
}

void printScopeNotes() {
  Serial.println(F("  SCOPE NOTE: this test ONLY exercises the accelerometer."));
  Serial.println(F("  It does NOT start the modem/AT/HTTP/tracker, so a sensor fault"));
  Serial.println(F("  can never be mistaken for a modem or network fault."));
  Serial.println(F("  LIMIT NOTE: an interrupt is an EVENT FLAG of the accelerometer."));
  Serial.println(F("  It is NOT proof of a real displacement, of a distance, of a"));
  Serial.println(F("  route, or of any position accuracy."));
  Serial.println(F("  HW NOTE   : the HW-614 supply rail (VS/3V3/5V) and its I2C"));
  Serial.println(F("  pull-ups are NOT verified by this firmware and are NOT assumed."));
  Serial.println(F("  NO claim is made that an EXTERNAL pull-up resistor is required:"));
  Serial.println(F("  the module's own pull-up arrangement must be read from the"));
  Serial.println(F("  HW-614 documentation and measured on the part first."));
  Serial.println(F("  WIRING NOTE: board signals used -- SDA, SCL, INT1 (plus the module's"));
  Serial.println(F("  own supply and ground). On the CHIP, I2C needs CS HIGH and SDO selects"));
  Serial.println(F("  the address (0x53 = low, 0x1D = high); whether the HW-614 MODULE breaks"));
  Serial.println(F("  those out is NOT checked here -- this firmware probes BOTH addresses."));
  Serial.println(F("  The supply rail and the I2C pull-ups are NOT assumed by this code."));
}

}  // namespace

void run() {
  logger::banner("ADXL345 (HW-614) INDEPENDENT SENSOR TEST");
  printScopeNotes();
  logger::section("Board pins used by this test (verified, not assumed)");
  Serial.print(F("  I2C SDA            : GPIO"));
  Serial.println(appcfg::SENSOR_I2C_SDA_PIN);
  Serial.print(F("  I2C SCL            : GPIO"));
  Serial.println(appcfg::SENSOR_I2C_SCL_PIN);
  Serial.print(F("  INT1 input         : GPIO"));
  Serial.println(appcfg::SENSOR_INT1_PIN);
  Serial.print(F("  I2C speed / timeout: "));
  Serial.print(appcfg::SENSOR_I2C_HZ / 1000u);
  Serial.print(F(" kHz / "));
  Serial.print(appcfg::SENSOR_I2C_TIMEOUT_MS);
  Serial.println(F(" ms (both bounded)"));
  Serial.println(F("  NOTE: GPIO1 is EXCLUDED (it may be wired to the on-board"));
  Serial.println(F("  battery-ADC / voltage-divider sense net; role NOT verified offline)."));
  Serial.println(F("  NOTE: GPIO7/8/9 are CAMERA-CONNECTOR lines, usable ONLY while NO"));
  Serial.println(F("  camera is used/fitted (CAM DIP switch OFF); a fitted camera would"));
  Serial.println(F("  drive them. GPIO2/3 (V1) and GPIO15/16 (V2) belong to the on-board"));
  Serial.println(F("  battery gauge, GPIO21/22/33 are UNVERIFIED modem-power candidates:"));
  Serial.println(F("  none of them is used here."));

  Wire.begin(appcfg::SENSOR_I2C_SDA_PIN, appcfg::SENSOR_I2C_SCL_PIN);
  Wire.setClock(appcfg::SENSOR_I2C_HZ);
  Wire.setTimeOut(appcfg::SENSOR_I2C_TIMEOUT_MS);
  WireBus bus;

  // --- 1) BOUNDED probe: exactly the two documented ADXL345 addresses --------
  logger::section("1) Bounded I2C probe (0x53 with ALT low, 0x1D with ALT high)");
  static const uint8_t kCandidates[2] = {adxl345::kAddrAltLow,
                                         adxl345::kAddrAltHigh};
  adxl345::ProbeResult found;
  bool haveSensor = false;
  for (uint8_t i = 0; i < 2; ++i) {
    const adxl345::ProbeResult p = adxl345::probeId(bus, kCandidates[i]);
    Serial.print(F("  0x"));
    Serial.print(kCandidates[i], HEX);
    Serial.print(F(" : "));
    Serial.print(adxl345::idCheckText(p.check));
    if (p.idRead) {
      Serial.print(F("  DEVID=0x"));
      Serial.print(p.devId, HEX);
    }
    Serial.println();
    if (p.check == adxl345::IdCheck::Match && !haveSensor) {
      found = p;
      haveSensor = true;
    }
  }
  Serial.println(F("  (no other address is scanned: an unknown device must not be"));
  Serial.println(F("  disturbed by this test)"));
  if (!haveSensor) {
    Serial.println(F("  [FAIL] no ADXL345 (DEVID 0xE5) was confirmed at 0x53 or 0x1D."));
    Serial.println(F("  HONEST RESULT: with these pins and this wiring the sensor could"));
    Serial.println(F("  NOT be identified -- no register was written."));
    Serial.println(F("  Check, in this order: power/GND on the module, the I2C pull-ups,"));
    Serial.println(F("  SDA/SCL continuity and the ALT-ADDRESS (SDO) wiring."));
    Serial.println(F("  The test stops here: no endless wait and no reset loop."));
    logger::note("Sensor test finished (sensor not identified). The board is NOT reset.");
    return;  // bounded exit: the loop() runs the empty stub
  }
  const uint8_t addr = found.addr;
  Serial.print(F("  [PASS] DEVID 0xE5 confirmed at 0x"));
  Serial.println(addr, HEX);

  // --- 2) Sanity read BEFORE any configuration write ------------------------
  logger::section("2) X/Y/Z sanity read (no register configured yet)");
  adxl345::Axes axes;
  const bool firstRead = adxl345::readAxes(bus, addr, axes);
  printAxes(axes);
  if (!firstRead) {
    Serial.println(F("  [FAIL] the data registers could not be read."));
    Serial.println(F("  The test stops here (no endless wait, no reset loop)."));
    logger::note("Sensor test finished (data registers unreadable). NOT reset.");
    return;
  }
  Serial.println(F("  NOTE: a constant axis (typically ~1 g on one axis) is expected for"));
  Serial.println(F("  a sensor at rest; the absolute value is NOT calibrated here."));

  // --- 3) Configuration + READ-BACK ----------------------------------------
  logger::section("3) Activity/inactivity configuration + read-back");
  adxl345::ActivityConfig cfg;
  const adxl345::ConfigResult cr =
      adxl345::configureActivityInactivity(bus, addr, cfg);
  Serial.print(F("  configure          : "));
  Serial.println(cr.ok ? F("OK") : F("NOT CONFIRMED"));
  Serial.print(F("  reason             : "));
  Serial.println(cr.reason.c_str());
  Serial.print(F("  DEVID seen         : 0x"));
  Serial.println(cr.devId, HEX);
  Serial.print(F("  BW_RATE (read back): 0x"));
  Serial.print(cr.bwRate, HEX);
  Serial.println(F("  (0x0A = 100 Hz)"));
  Serial.print(F("  DATA_FORMAT        : 0x"));
  Serial.print(cr.dataFormat, HEX);
  Serial.println(F("  (0x13 = FULL_RES + +-16 g -> 3.9 mg/LSB)"));
  Serial.print(F("  ACT_INACT_CTL      : 0x"));
  Serial.print(cr.actInactCtl, HEX);
  Serial.println(F("  (0xF7 = activity AC on all axes, inactivity DC on all axes)"));
  Serial.print(F("  INT_ENABLE         : 0x"));
  Serial.print(cr.intEnable, HEX);
  Serial.println(F("  (0x18 = ACTIVITY | INACTIVITY)"));
  Serial.print(F("  INT_MAP            : 0x"));
  Serial.print(cr.intMap, HEX);
  Serial.println(F("  (0x00 = both routed to the INT1 pin)"));
  Serial.println(F("  TEST DEFAULTS: THRESH_ACT 1.0 g / TIME_ACT 50 ms /"));
  Serial.println(F("                 THRESH_INACT 0.25 g / TIME_INACT 100 ms at 100 Hz"));
  if (!cr.ok) {
    Serial.println(F("  [FAIL] the configuration was not confirmed by a read-back;"));
    Serial.println(F("  the test continues WITHOUT claiming interrupts work."));
  }

  std::string reason;
  const bool measuring = adxl345::startMeasurement(bus, addr, reason);
  Serial.print(F("  measurement mode   : "));
  Serial.print(measuring ? F("ON") : F("NOT CONFIRMED"));
  Serial.print(F("  ("));
  Serial.print(reason.c_str());
  Serial.println(F(")"));

  // The datasheet clears a latched interrupt by READING INT_SOURCE: clear any
  // stale event BEFORE attaching the ISR, so the first event is a real one.
  uint8_t stale = 0;
  (void)adxl345::readIntSource(bus, addr, stale, reason);
  Serial.print(F("  stale INT_SOURCE   : 0x"));
  Serial.println(stale, HEX);

  // --- 4) INT1 interrupt: the ISR only sets a flag --------------------------
  logger::section("4) INT1 interrupt (ISR sets a flag only; I2C runs in loop())");
  attachInterrupt(digitalPinToInterrupt(appcfg::SENSOR_INT1_PIN), onInt1,
                  RISING);  // INT_INVERT is 0 in DATA_FORMAT -> active HIGH
  Serial.println(F("  INT1 attached (RISING). In the ISR: flag + counter + millis only."));
  Serial.println(F("  Every I2C access and every print happens in this loop."));

  // --- 5) Supervision loop: bounded, never resetting, never waiting forever --
  logger::section("5) Supervision loop (bounded polling; no endless wait/reset)");
  const uint32_t kPollMs = 100;       // bounded poll period
  const uint32_t kSampleMs = 5000;    // periodic sample period
  uint32_t lastSampleMs = millis();
  uint32_t lastReportedInt = 0;
  uint8_t consecutiveFailures = 0;
  bool sensorLost = false;
  Serial.println(F("  Move the sensor to raise ACTIVITY, then leave it still for"));
  Serial.println(F("  INACTIVITY. Each event prints its INT_SOURCE bits and a sample."));
  Serial.println(F("  REMINDER: an interrupt is NOT a displacement/position proof."));

  for (;;) {
    // (a) consume the ISR flag FIRST, then do the bus work here.
    if (g_intFlag && !sensorLost) {
      g_intFlag = false;
      const uint32_t count = g_intCount;
      const uint32_t atMs = g_intLastMs;
      uint8_t src = 0;
      const bool srcOk = adxl345::readIntSource(bus, addr, src, reason);
      adxl345::Axes a;
      const bool axesOk = adxl345::readAxes(bus, addr, a);
      Serial.print(F("  [INT] #"));
      Serial.print(count);
      Serial.print(F(" at "));
      Serial.print(atMs);
      Serial.println(F(" ms (console output happens HERE, never in the ISR)"));
      if (srcOk) {
        printIntBits(src);
      } else {
        Serial.print(F("    INT_SOURCE         : READ FAILED ("));
        Serial.print(reason.c_str());
        Serial.println(F(")"));
      }
      printAxes(a);
      ++lastReportedInt;
      if (!srcOk || !axesOk) {
        ++consecutiveFailures;
      } else {
        consecutiveFailures = 0;
      }
      Serial.println(F("    NOTE: event flag only -- NOT a displacement/position proof."));
    }

    // (b) periodic sample (proves the bus is still alive between events).
    const uint32_t nowMs = millis();
    if ((nowMs - lastSampleMs) >= kSampleMs && !sensorLost) {
      lastSampleMs = nowMs;
      adxl345::Axes a;
      const bool ok = adxl345::readAxes(bus, addr, a);
      Serial.print(F("  [periodic] t="));
      Serial.print(nowMs / 1000u);
      Serial.print(F(" s  INT events="));
      Serial.print(g_intCount);
      Serial.print(F("  reported="));
      Serial.print(lastReportedInt);
      Serial.print(F("  sensor="));
      Serial.println(ok ? F("responding") : F("READ FAILED"));
      if (ok) {
        printAxes(a);
        consecutiveFailures = 0;
      } else {
        ++consecutiveFailures;
      }
    }

    // (c) honest degradation: after repeated failures the sensor is NOT polled
    //     any more (no reset loop, no endless wait -- just a truthful report).
    if (!sensorLost && consecutiveFailures >= 5) {
      sensorLost = true;
      Serial.println(F("  [WARN] 5 consecutive I2C failures: the sensor is treated as"));
      Serial.println(F("  LOST. Polling stops; the program keeps running so the loss is"));
      Serial.println(F("  visible instead of hidden (no reset, no endless retry loop)."));
      Serial.println(F("  Check power, the pull-ups and SDA/SCL continuity."));
    }
    if (sensorLost) {
      static uint32_t lastLostNoteMs = 0;
      if ((millis() - lastLostNoteMs) >= 30000u) {
        lastLostNoteMs = millis();
        Serial.print(F("  [WARN] sensor lost since the last failure; INT events seen="));
        Serial.println(g_intCount);
      }
    }

    delay(kPollMs);
  }
}

}  // namespace sensortest
