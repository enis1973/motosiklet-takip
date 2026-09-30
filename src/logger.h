#pragma once

#include <Arduino.h>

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
// and replace everything in between with '*'. Non-digit characters are dropped.
inline String maskIdent(const String& s) {
  String digits;
  digits.reserve(s.length());
  for (size_t i = 0; i < s.length(); ++i) {
    const char c = s[i];
    if (c >= '0' && c <= '9') {
      digits += c;
    }
  }
  if (digits.length() <= 6) {
    return String(F("****"));
  }
  String out;
  out.reserve(digits.length());
  for (size_t i = 0; i < digits.length(); ++i) {
    if (i < 4 || i >= digits.length() - 2) {
      out += digits[i];
    } else {
      out += '*';
    }
  }
  return out;
}

}  // namespace logger
