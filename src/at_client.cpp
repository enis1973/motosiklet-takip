#include "at_client.h"

AtClient::AtClient(HardwareSerial& serial, int rxPin, int txPin, uint32_t baud)
    : _serial(serial), _rxPin(rxPin), _txPin(txPin), _baud(baud) {}

void AtClient::begin() {
  _serial.begin(_baud, SERIAL_8N1, _rxPin, _txPin);
  delay(50);
  clearRx();
}

void AtClient::clearRx() {
  while (_serial.available()) {
    (void)_serial.read();
  }
}

bool AtClient::sendOnce(const char* command, String& response, uint32_t timeoutMs) {
  clearRx();
  response = "";
  String line;
  line.reserve(128);

  _serial.print(command);
  _serial.print("\r\n");

  bool gotOk = false;
  bool gotError = false;

  const unsigned long start = millis();
  while ((millis() - start) < timeoutMs) {
    while (_serial.available()) {
      const char c = (char)_serial.read();
      if (c == '\n') {
        line.trim();
        if (line.length() > 0) {
          if (line == "OK") {
            gotOk = true;
          } else if (line.startsWith("ERROR") || line.startsWith("+CME ERROR") ||
                     line.startsWith("+CMS ERROR")) {
            gotError = true;
            response += line;
            response += '\n';
          } else {
            response += line;
            response += '\n';
          }
        }
        line = "";
      } else if (c != '\r') {
        line += c;
      }
    }
    if (gotOk || gotError) {
      break;
    }
    delay(1);
  }

  if (!gotOk && !gotError) {
    _lastError = String(F("timeout after ")) + timeoutMs + F(" ms");
  } else if (gotError) {
    _lastError = F("modem returned ERROR");
  } else {
    _lastError = "";
  }
  return gotOk;
}

bool AtClient::send(const char* command,
                    String& response,
                    uint32_t timeoutMs,
                    uint8_t retries) {
  String resp;
  for (uint8_t attempt = 0; attempt <= retries; ++attempt) {
    if (sendOnce(command, resp, timeoutMs)) {
      response = resp;
      return true;
    }
    delay(100);
  }
  response = resp;
  return false;
}

bool AtClient::sendExpectContains(const char* command,
                                  const char* token,
                                  String& response,
                                  uint32_t timeoutMs,
                                  uint8_t retries) {
  if (!send(command, response, timeoutMs, retries)) {
    return false;
  }
  return response.indexOf(token) >= 0;
}
