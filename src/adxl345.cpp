#include "adxl345.h"

// ---------------------------------------------------------------------------
// ADXL345 register core (see adxl345.h for the rules this file must satisfy).
//
// The core performs NO waiting, NO retry and NO local loop: every call is a
// bounded sequence of bus transactions. If a transaction fails the failure is
// REPORTED, never hidden behind a default value.
// ---------------------------------------------------------------------------

namespace adxl345 {

const char* idCheckText(IdCheck check) {
  switch (check) {
    case IdCheck::NotPresent:
      return "NOT PRESENT (no ACK at this address)";
    case IdCheck::WrongDevice:
      return "WRONG DEVICE (ACK, but DEVID != 0xE5)";
    case IdCheck::Match:
      return "MATCH (DEVID == 0xE5)";
  }
  return "UNKNOWN";
}

ProbeResult probeId(Bus& bus, uint8_t addr) {
  ProbeResult r;
  r.addr = addr;
  uint8_t id = 0;
  if (!bus.read(addr, kRegDevId, &id, 1)) {
    r.check = IdCheck::NotPresent;
    r.idRead = false;
    return r;
  }
  r.idRead = true;
  r.devId = id;
  r.check = (id == kDevIdExpected) ? IdCheck::Match : IdCheck::WrongDevice;
  return r;
}

int16_t decodeRawAxis(uint8_t low, uint8_t high) {
  // The device presents each axis as two registers whose combined value is
  // already two's-complement (datasheet). Interpreting the pair as a signed
  // 16-bit number is therefore the documented conversion -- no shifting or
  // sign repair is invented here.
  return static_cast<int16_t>((static_cast<uint16_t>(high) << 8) |
                              static_cast<uint16_t>(low));
}

double rawToMilliG(int16_t raw) {
  return static_cast<double>(raw) * kMilliGPerLsb;
}

bool readAxes(Bus& bus, uint8_t addr, Axes& out) {
  uint8_t raw[6] = {0};
  if (!bus.read(addr, kRegDataX0, raw, sizeof(raw))) {
    out.valid = false;
    return false;
  }
  out.xRaw = decodeRawAxis(raw[0], raw[1]);
  out.yRaw = decodeRawAxis(raw[2], raw[3]);
  out.zRaw = decodeRawAxis(raw[4], raw[5]);
  out.xMilliG = rawToMilliG(out.xRaw);
  out.yMilliG = rawToMilliG(out.yRaw);
  out.zMilliG = rawToMilliG(out.zRaw);
  out.valid = true;
  return true;
}

ConfigResult configureActivityInactivity(Bus& bus, uint8_t addr,
                                        const ActivityConfig& cfg) {
  ConfigResult r;
  // SAFETY: never configure a device whose identity was not confirmed. An
  // unknown chip at this address stays untouched (no register is written).
  const ProbeResult id = probeId(bus, addr);
  r.devId = id.devId;
  if (id.check != IdCheck::Match) {
    r.ok = false;
    r.reason = std::string("refused: ") + idCheckText(id.check) +
               " -- no register was written";
    return r;
  }

  // Measurement range + resolution FIRST, so every later scale statement refers
  // to a configuration this code itself wrote.
  if (!bus.write(addr, kRegBwRate, cfg.bwRate)) {
    r.reason = "BW_RATE write failed";
    return r;
  }
  if (!bus.write(addr, kRegDataFormat,
                 static_cast<uint8_t>(kDataFormatFullRes |
                                      kDataFormatRange16g))) {
    r.reason = "DATA_FORMAT write failed";
    return r;
  }
  if (!bus.write(addr, kRegThreshAct, cfg.threshAct)) {
    r.reason = "THRESH_ACT write failed";
    return r;
  }
  if (!bus.write(addr, kRegTimeAct, cfg.timeAct)) {
    r.reason = "TIME_ACT write failed";
    return r;
  }
  if (!bus.write(addr, kRegThreshInact, cfg.threshInact)) {
    r.reason = "THRESH_INACT write failed";
    return r;
  }
  if (!bus.write(addr, kRegTimeInact, cfg.timeInact)) {
    r.reason = "TIME_INACT write failed";
    return r;
  }
  // ACTIVITY = AC coupled on all three axes; INACTIVITY = DC coupled on all
  // three axes (the documented coupling for a "is it still being moved" test).
  const uint8_t ctl = static_cast<uint8_t>(kActAcCoupled | kActAllAxes |
                                          kInactDcCoupled | kInactAllAxes);
  if (!bus.write(addr, kRegActInactCtl, ctl)) {
    r.reason = "ACT_INACT_CTL write failed";
    return r;
  }
  // INT_MAP: a CLEAR bit routes the event to INT1, a SET bit to INT2.
  const uint8_t intMap = static_cast<uint8_t>(
      (cfg.activityToInt1 ? 0x00 : kIntActivity) |
      (cfg.inactivityToInt1 ? 0x00 : kIntInactivity));
  if (!bus.write(addr, kRegIntMap, intMap)) {
    r.reason = "INT_MAP write failed";
    return r;
  }
  const uint8_t intEnable = static_cast<uint8_t>(kIntActivity | kIntInactivity);
  if (!bus.write(addr, kRegIntEnable, intEnable)) {
    r.reason = "INT_ENABLE write failed";
    return r;
  }

  // READ-BACK: the caller reports what the device actually holds. Each register
  // is read at its OWN address -- 0x28..0x2A are NOT INT_ENABLE/INT_MAP (the
  // registers in between are reserved), so a "clever" burst read here would
  // report a wrong, reserved byte as the interrupt configuration.
  uint8_t backCtl = 0;
  uint8_t backEn = 0;
  uint8_t backMap = 0;
  uint8_t backPower = 0;
  uint8_t backFmt = 0;
  uint8_t backBw = 0;
  const bool rbCtl = bus.read(addr, kRegActInactCtl, &backCtl, 1);
  const bool rbEn = bus.read(addr, kRegIntEnable, &backEn, 1);
  const bool rbMap = bus.read(addr, kRegIntMap, &backMap, 1);
  const bool rbMeta = bus.read(addr, kRegPowerCtl, &backPower, 1) &&
                      bus.read(addr, kRegDataFormat, &backFmt, 1) &&
                      bus.read(addr, kRegBwRate, &backBw, 1);
  r.readBackOk = rbCtl && rbEn && rbMap && rbMeta;
  r.actInactCtl = backCtl;
  r.intEnable = backEn;
  r.intMap = backMap;
  r.powerCtl = backPower;
  r.dataFormat = backFmt;
  r.bwRate = backBw;
  r.ok = r.readBackOk;
  r.reason = r.readBackOk
                 ? "configured and read back"
                 : "configured, but the read-back did NOT complete (the values "
                   "reported below are not confirmed)";
  return r;
}

bool startMeasurement(Bus& bus, uint8_t addr, std::string& reason) {
  const ProbeResult id = probeId(bus, addr);
  if (id.check != IdCheck::Match) {
    reason = std::string("refused: ") + idCheckText(id.check) +
             " -- POWER_CTL was not written";
    return false;
  }
  if (!bus.write(addr, kRegPowerCtl, kPowerCtlMeasure)) {
    reason = "POWER_CTL write failed";
    return false;
  }
  uint8_t back = 0;
  if (!bus.read(addr, kRegPowerCtl, &back, 1)) {
    reason = "POWER_CTL read-back failed";
    return false;
  }
  if ((back & kPowerCtlMeasure) == 0) {
    reason = "POWER_CTL read back WITHOUT the MEASURE bit";
    return false;
  }
  reason = "measurement mode confirmed (MEASURE bit read back)";
  return true;
}

bool readIntSource(Bus& bus, uint8_t addr, uint8_t& source,
                   std::string& reason) {
  uint8_t src = 0;
  if (!bus.read(addr, kRegIntSource, &src, 1)) {
    reason = "INT_SOURCE read failed";
    return false;
  }
  source = src;
  reason = "INT_SOURCE read (this read also CLEARS the interrupt latch)";
  return true;
}

}  // namespace adxl345
