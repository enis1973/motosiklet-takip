#pragma once

#include <Arduino.h>

#include "at_stream.h"

// ---------------------------------------------------------------------------
// Hardware adapter: the ONLY place where the AT client touches the UART.
//
// Keeping this in a separate (Arduino-only) header is what lets the AT client
// and the parsers stay free of Arduino dependencies and therefore testable on
// the host without a board.
//
// Pins/baud come from src/config.h and are unchanged by the diagnostic-only
// scope of this release.
// ---------------------------------------------------------------------------
class ArduinoUartStream : public at::ByteStream {
 public:
  ArduinoUartStream(HardwareSerial& serial, int rxPin, int txPin, uint32_t baud)
      : _serial(serial), _rxPin(rxPin), _txPin(txPin), _baud(baud) {}

  void begin() override { _serial.begin(_baud, SERIAL_8N1, _rxPin, _txPin); }

  int available() override { return _serial.available(); }

  int read() override { return _serial.read(); }

  void write(const char* data, size_t len) override {
    _serial.write(reinterpret_cast<const uint8_t*>(data), len);
  }

 private:
  HardwareSerial& _serial;
  int _rxPin;
  int _txPin;
  uint32_t _baud;
};
