#include "time_feed.h"

namespace timefeed {

bool parseMessage(const std::string& line, uint32_t& outEpoch) {
  outEpoch = 0;

  static const char kPrefix[] = "TIME:";
  const size_t prefixLen = sizeof(kPrefix) - 1;  // 5, without the NUL

  if (line.size() <= prefixLen) {
    return false;
  }
  if (line.compare(0, prefixLen, kPrefix, prefixLen) != 0) {
    return false;
  }
  const std::string digits = line.substr(prefixLen);
  if (digits.empty() || digits.size() > 10) {
    return false;  // bounded value length
  }

  // Overflow-safe, digits-only conversion (no locale, no sign, no whitespace).
  uint64_t value = 0;
  for (size_t i = 0; i < digits.size(); ++i) {
    if (digits[i] < '0' || digits[i] > '9') {
      return false;
    }
    value = value * 10ull + static_cast<uint64_t>(digits[i] - '0');
    if (value > 0xFFFFFFFFull) {
      return false;
    }
  }
  if (value < kMinEpochUtc || value >= kMaxEpochUtc) {
    return false;  // implausible -> refuse rather than use a wrong clock
  }
  outEpoch = static_cast<uint32_t>(value);
  return true;
}

}  // namespace timefeed
