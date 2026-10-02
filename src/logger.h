#pragma once

#include <Arduino.h>

#include <string>

#include "parsers.h"

// ---------------------------------------------------------------------------
// Small helpers for readable, human-friendly serial output.
// Follows the project rule: the IMEI is masked in the default log.
// ---------------------------------------------------------------------------

namespace logger {

inline void banner(const char* text) {
  Serial.println();
  Serial.println(F("========================================================"));
  Serial.println(text);
  Serial.println(F("========================================================"));
}

inline void section(const char* text) {
  Serial.println();
  Serial.print(F("--- "));
  Serial.print(text);
  Serial.println(F(" ---"));
}

inline void field(const char* label, const String& value) {
  Serial.print(F("  "));
  Serial.print(label);
  Serial.print(F(": "));
  Serial.println(value);
}

inline void note(const char* text) {
  Serial.print(F("  > "));
  Serial.println(text);
}

// Mask an identifier such as an IMEI: keep the first 4 and the last 2 digits
// and replace everything in between with '*'. Thin Arduino wrapper around the
// single, host-tested implementation in parsers.h.
inline String maskIdent(const String& s) {
  return String(parsers::maskIdentifier(std::string(s.c_str())).c_str());
}

}  // namespace logger
