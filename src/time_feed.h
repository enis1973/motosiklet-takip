#pragma once

#include <cstdint>
#include <string>

// ---------------------------------------------------------------------------
// Laptop-provided UTC over the USB console (Arduino-free, host-testable).
//
// The certificate-verified HTTPS test needs a CORRECT clock. This module defines
// the ONE fixed message the firmware accepts on its USB console:
//
//     TIME:<epoch>            (epoch = seconds since 1970, 1..10 digits)
//
// The firmware prints kRequestToken on the USB console and waits a BOUNDED time
// for that message (see scripts/send-utc-time.ps1). Rules:
//   * the message is read ONLY from the ESP32 USB console (Serial) -- never the
//     modem UART -- and is NEVER turned into a free-form AT command; a validated
//     epoch is used solely to set the modem clock via AT+CCLK;
//   * the input length, the format and the wait are all bounded;
//   * the epoch must fall in a sane window, so garbage is rejected;
//   * NO date is embedded in the firmware and NO Wi-Fi/NTP is involved.
// ---------------------------------------------------------------------------

namespace timefeed {

// The exact token the firmware prints to request the time. The helper script
// waits for this substring before sending the TIME:<epoch> message.
constexpr const char* kRequestToken = "TIME_REQUEST";

// Sane epoch window (THRESHOLDS only, never an embedded date to use):
//   kMinEpochUtc = 2024-01-01T00:00:00Z (inclusive)
//   kMaxEpochUtc = 2100-01-01T00:00:00Z (exclusive)
constexpr uint32_t kMinEpochUtc = 1704067200u;
constexpr uint32_t kMaxEpochUtc = 4102444800u;

// Parses a console line. Accepts EXACTLY "TIME:<1..10 digits>" with no other
// characters, and only when the value is inside [kMinEpochUtc, kMaxEpochUtc).
// Returns false (and leaves outEpoch 0) for anything else.
bool parseMessage(const std::string& line, uint32_t& outEpoch);

}  // namespace timefeed
