#include "run_state.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// ---------------------------------------------------------------------------
// Encoding rules (kept deliberately trivial so a corrupt/truncated record can
// never be mistaken for valid data):
//   * ONE line: key=value pairs separated by ';';
//   * keys are fixed and short: boot, rst, gnss, http, status, err, fw;
//   * values contain no ';', '=' or newline (encode() sanitises the only
//     free-form field, the firmware stamp);
//   * decode() never fails: an unreadable field keeps the caller's default.
// ---------------------------------------------------------------------------

namespace runstate {

namespace {

void appendU32(std::string& out, const char* key, uint32_t value) {
  char buf[48];
  std::snprintf(buf, sizeof(buf), "%s=%lu;", key,
                static_cast<unsigned long>(value));
  out += buf;
}

std::string trim(const std::string& in) {
  size_t b = 0;
  size_t e = in.size();
  while (b < e && (in[b] == ' ' || in[b] == '\t' || in[b] == '\r' ||
                   in[b] == '\n')) {
    ++b;
  }
  while (e > b && (in[e - 1] == ' ' || in[e - 1] == '\t' || in[e - 1] == '\r' ||
                   in[e - 1] == '\n')) {
    --e;
  }
  return in.substr(b, e - b);
}

}  // namespace

const char* errorClassText(ErrorClass c) {
  switch (c) {
    case ErrorClass::None:
      return "NONE";
    case ErrorClass::Gnss:
      return "GNSS";
    case ErrorClass::Network:
      return "NETWORK";
    case ErrorClass::Http:
      return "HTTP";
    case ErrorClass::AtDesync:
      return "AT_DESYNC";
    case ErrorClass::Storage:
      return "STORAGE";
  }
  return "UNKNOWN";
}

bool errorClassFromText(const std::string& text, ErrorClass& out) {
  if (text == "NONE") {
    out = ErrorClass::None;
  } else if (text == "GNSS") {
    out = ErrorClass::Gnss;
  } else if (text == "NETWORK") {
    out = ErrorClass::Network;
  } else if (text == "HTTP") {
    out = ErrorClass::Http;
  } else if (text == "AT_DESYNC") {
    out = ErrorClass::AtDesync;
  } else if (text == "STORAGE") {
    out = ErrorClass::Storage;
  } else {
    return false;
  }
  return true;
}

std::string sanitizeField(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    if (c == ';' || c == '=' || c == '\r' || c == '\n') {
      out += '_';
    } else {
      out += c;
    }
  }
  return out;
}

std::string encode(const Record& r) {
  std::string out;
  out.reserve(128);
  appendU32(out, "boot", r.bootCount);
  appendU32(out, "rst", static_cast<uint32_t>(r.lastResetReason < 0
                                                  ? 4294967295u
                                                  : r.lastResetReason));
  appendU32(out, "gnss", r.lastGnssEpoch);
  appendU32(out, "http", r.lastHttpEpoch);
  appendU32(out, "status", static_cast<uint32_t>(r.lastHttpStatus < 0
                                                     ? 4294967295u
                                                     : r.lastHttpStatus));
  out += "err=";
  out += errorClassText(r.lastError);
  out += ';';
  out += "fw=";
  out += sanitizeField(std::string(r.firmware));
  out += ';';
  if (out.size() > kMaxEncodedLen) {
    // A hard cap: the record is a few short fields; if a pathological firmware
    // stamp ever exceeded the budget, the stamp is dropped rather than the
    // record being truncated mid-field.
    out.assign(out.substr(0, out.find("fw=")));
    out += "fw=TRUNCATED;";
  }
  return out;
}

bool decode(const std::string& text, Record& out) {
  bool any = false;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t semi = text.find(';', pos);
    const std::string field =
        text.substr(pos, semi == std::string::npos ? std::string::npos
                                                   : semi - pos);
    pos = (semi == std::string::npos) ? text.size() : semi + 1;
    const size_t eq = field.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    const std::string key = trim(field.substr(0, eq));
    const std::string value = trim(field.substr(eq + 1));
    if (key.empty() || value.empty()) {
      continue;
    }
    const uint32_t num = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
    if (key == "boot") {
      out.bootCount = num;
      any = true;
    } else if (key == "rst") {
      out.lastResetReason = (num == 4294967295u) ? -1 : static_cast<int>(num);
      any = true;
    } else if (key == "gnss") {
      out.lastGnssEpoch = num;
      any = true;
    } else if (key == "http") {
      out.lastHttpEpoch = num;
      any = true;
    } else if (key == "status") {
      out.lastHttpStatus = (num == 4294967295u) ? -1 : static_cast<int>(num);
      any = true;
    } else if (key == "err") {
      ErrorClass cls = ErrorClass::None;
      if (errorClassFromText(value, cls)) {
        out.lastError = cls;
        any = true;
      }
    } else if (key == "fw") {
      std::snprintf(out.firmware, sizeof(out.firmware), "%s", value.c_str());
      any = true;
    }
  }
  return any;
}

bool shouldWrite(uint32_t nowMs, uint32_t lastWriteMs, bool changed,
                 uint32_t minGapMs) {
  if (!changed) {
    return false;  // only TRANSITIONS are persisted, never periodic state
  }
  if (lastWriteMs == 0) {
    return true;   // nothing written yet in this boot
  }
  return (nowMs - lastWriteMs) >= minGapMs;  // wraparound-safe unsigned delta
}

}  // namespace runstate
