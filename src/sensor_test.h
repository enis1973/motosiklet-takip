#pragma once

// ---------------------------------------------------------------------------
// Independent ADXL345 (HW-614) sensor test -- opt-in `...-adxl345` environment.
//
// `run()` is called ONCE from setup() and, after a bounded startup phase, enters
// a bounded supervision loop that reports activity/inactivity events coming from
// the INT1 interrupt. It never touches the modem, the network, the SD card or
// the tracker, and it never resets the board.
//
// The full contract (bounded probe of only 0x53/0x1D, DEVID 0x00 == 0xE5 before
// ANY write, an ISR that only sets a flag/counter/timestamp, and the explicit
// statement that an interrupt is NOT displacement or position-accuracy proof)
// is documented in src/sensor_test.cpp.
// ---------------------------------------------------------------------------

namespace sensortest {

void run();

}  // namespace sensortest
