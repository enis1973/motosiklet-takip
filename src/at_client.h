#pragma once

#include <Arduino.h>

// ---------------------------------------------------------------------------
// Minimal, bounded AT command client for the A7670E.
//
// Design rules:
//   * Every call has a timeout; nothing blocks forever.
//   * Retries are limited and caller-controlled.
//   * This is NOT an interactive AT console. Only the firmware issues a fixed,
//     hard-coded set of commands. No user input is ever forwarded.
// ---------------------------------------------------------------------------
class AtClient {
 public:
  AtClient(HardwareSerial& serial, int rxPin, int txPin, uint32_t baud);

  // Initialise the underlying hardware UART.
  void begin();

  // Send one command and wait up to `timeoutMs` for a final result.
  // Returns true when "OK" was received.
  // All response lines (without the terminating OK) are appended to `response`.
  // `retries` = number of ADDITIONAL attempts (bounded).
  bool send(const char* command,
            String& response,
            uint32_t timeoutMs = 5000,
            uint8_t retries = 0);

  // Convenience helper: true when the OK-terminated response contains `token`.
  bool sendExpectContains(const char* command,
                          const char* token,
                          String& response,
                          uint32_t timeoutMs = 5000,
                          uint8_t retries = 0);

  // Human-readable description of the most recent failure ("" when successful).
  const String& lastError() const { return _lastError; }

 private:
  bool sendOnce(const char* command, String& response, uint32_t timeoutMs);
  void clearRx();

  HardwareSerial& _serial;
  int _rxPin;
  int _txPin;
  uint32_t _baud;
  String _lastError;
};
