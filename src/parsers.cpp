#include "parsers.h"

#include <cmath>
#include <limits>

namespace parsers {
namespace {

// Digit-count caps. They turn "over-long input" into an explicit rejection
// instead of an integer overflow that would wrap to a bogus (or zero) value.
constexpr size_t kLatitudeWholeDigits = 4;     // ddmm
constexpr size_t kLongitudeWholeDigits = 5;    // dddmm
// The A76XX GNSS Application Note documents ddmm.mmmmmm / dddmm.mmmmmm, so a
// valid position may carry as many as SIX fractional digits. 1..6 is accepted.
constexpr size_t kMaxCoordinateFractionDigits = 6;
constexpr size_t kMaxSmallFieldDigits = 9;     // stat/tac/ci/rssi/ber
constexpr size_t kMaxFlagDigits = 2;           // <n> (0..2 in practice)
constexpr size_t kMaxMetricIntDigits = 6;      // alt/speed/course whole part
constexpr size_t kMaxMetricFracDigits = 4;     // alt/speed/course fraction

bool allDigits(const std::string& s) {
  if (s.empty()) {
    return false;
  }
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] < '0' || s[i] > '9') {
      return false;
    }
  }
  return true;
}

// Bounded, overflow-checked digits-only conversion.
// Rejects an empty string, a run longer than `maxDigits`, and (defensively) any
// accumulation that would exceed INT_MAX. On failure it returns false and does
// NOT touch `out`: callers must report "not measured", never fall back to 0.
bool toIntBounded(const std::string& s, size_t maxDigits, int& out) {
  if (!allDigits(s) || s.size() > maxDigits) {
    return false;
  }
  int value = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    const int digit = s[i] - '0';
    if (value > (std::numeric_limits<int>::max() - digit) / 10) {
      return false;  // would overflow: refuse instead of wrapping
    }
    value = value * 10 + digit;
  }
  out = value;
  return true;
}

// Bounded, locale-independent decimal parser for the optional GNSS metric
// fields. Accepts an optional sign, 1..kMaxMetricIntDigits integer digits and
// an optional '.' plus 1..kMaxMetricFracDigits fraction digits. Everything else
// (letters, 'e' exponents, "inf"/"nan", over-long runs) is rejected instead of
// being handed to atof(), which would silently accept several of those.
bool parseBoundedDouble(const std::string& s, double& out) {
  if (s.empty()) {
    return false;
  }
  size_t i = 0;
  bool negative = false;
  if (s[i] == '+' || s[i] == '-') {
    negative = (s[i] == '-');
    ++i;
  }
  const size_t intStart = i;
  while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
    ++i;
  }
  const size_t intDigits = i - intStart;
  if (intDigits == 0 || intDigits > kMaxMetricIntDigits) {
    return false;
  }
  double value = 0.0;
  for (size_t k = intStart; k < i; ++k) {
    value = value * 10.0 + static_cast<double>(s[k] - '0');
  }
  if (i < s.size()) {
    if (s[i] != '.') {
      return false;
    }
    ++i;
    const size_t fracStart = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
      ++i;
    }
    const size_t fracDigits = i - fracStart;
    if (fracDigits == 0 || fracDigits > kMaxMetricFracDigits) {
      return false;
    }
    double scale = 1.0;
    for (size_t k = fracStart; k < i; ++k) {
      scale /= 10.0;
      value += static_cast<double>(s[k] - '0') * scale;
    }
  }
  if (i != s.size()) {
    return false;  // trailing garbage
  }
  out = negative ? -value : value;
  return std::isfinite(out);
}

// Strip one pair of surrounding double quotes. The EPS registration answer
// quotes its TAC/CI sub-fields (for example `"1234"`), so this must happen
// before any numeric validation.
std::string unquote(const std::string& s) {
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    return s.substr(1, s.size() - 2);
  }
  return s;
}

// Parse the documented coordinate field:
//   * latitude  -> "ddmm.mmmmmm"  (EXACTLY 4 digits before the decimal point)
//   * longitude -> "dddmm.mmmmmm" (EXACTLY 5 digits before the decimal point)
// `wholeDigits` is 4 or 5 accordingly, `maxDegrees` is 90 for latitude and 180
// for longitude.
//
// Safety rules applied here:
//   * the whole part must have exactly `wholeDigits` digits -- too short, too
//     long or non-numeric is rejected (an over-long run can never be truncated
//     into a plausible-looking value);
//   * the fraction is parsed digit by digit with a hard 1..6 digit cap (the
//     A76XX format is ddmm.mmmmmm). It is NEVER converted to an unbounded
//     integer, so a 30-digit run cannot wrap;
//   * the result must be finite, minutes < 60 and degrees <= maxDegrees; at the
//     90/180 boundary the minutes must be exactly zero.
//
// PRIVACY: on ANY failure the SAME generic reason is reported and the field's
// own digits are NEVER copied into it. A rejected position therefore cannot leak
// back through a log line, a report reason string or an error message.
bool parseDdmm(const std::string& field,
               size_t wholeDigits,
               int maxDegrees,
               double& outDegrees,
               std::string& reason) {
  static const char kInvalid[] = "coordinate precision/range invalid";
  reason = kInvalid;

  if (field.empty()) {
    return false;
  }

  const size_t dot = field.find('.');
  if (dot == std::string::npos) {
    return false;
  }

  const std::string intPart = field.substr(0, dot);
  const std::string fracPart = field.substr(dot + 1);

  if (intPart.size() != wholeDigits) {
    return false;
  }
  if (!allDigits(intPart)) {
    return false;
  }
  if (fracPart.empty() || fracPart.size() > kMaxCoordinateFractionDigits) {
    return false;
  }
  if (!allDigits(fracPart)) {
    return false;
  }

  int packed = 0;
  if (!toIntBounded(intPart, wholeDigits, packed)) {
    return false;
  }

  const int degrees = packed / 100;
  const int minutesWhole = packed % 100;

  // Bounded fraction: accumulated as a double, digit by digit.
  double minutes = static_cast<double>(minutesWhole);
  double scale = 1.0;
  for (size_t i = 0; i < fracPart.size(); ++i) {
    scale /= 10.0;
    minutes += static_cast<double>(fracPart[i] - '0') * scale;
  }

  if (minutes < 0.0 || minutes >= 60.0) {
    return false;
  }
  if (degrees > maxDegrees || (degrees == maxDegrees && minutes > 0.0)) {
    return false;
  }

  const double result = static_cast<double>(degrees) + minutes / 60.0;
  if (!std::isfinite(result) || result < 0.0 ||
      result > static_cast<double>(maxDegrees)) {
    return false;
  }

  outDegrees = result;
  return true;
}

// Try to read a position quartet starting at fields[i]:
//   <lat ddmm.mmmm>,<N|S>,<long dddmm.mmmm>,<E|W>
// Both coordinates pass through parseDdmm (exact digit counts, minute/degree
// range checks and a bounded fraction). Used by AT+CGNSSINFO, whose leading
// metadata fields differ between firmware builds.
bool tryQuartetAt(const std::vector<std::string>& f,
                  size_t i,
                  double& lat,
                  char& ns,
                  double& lon,
                  char& ew) {
  if (i + 3 >= f.size()) {
    return false;
  }
  const std::string& nsField = f[i + 1];
  const std::string& ewField = f[i + 3];
  if (nsField.size() != 1 || (nsField[0] != 'N' && nsField[0] != 'S')) {
    return false;
  }
  if (ewField.size() != 1 || (ewField[0] != 'E' && ewField[0] != 'W')) {
    return false;
  }

  std::string reason;
  double latDegrees = 0.0;
  double lonDegrees = 0.0;
  if (!parseDdmm(f[i], kLatitudeWholeDigits, 90, latDegrees, reason)) {
    return false;
  }
  if (!parseDdmm(f[i + 2], kLongitudeWholeDigits, 180, lonDegrees, reason)) {
    return false;
  }

  const double la = (nsField[0] == 'S') ? -latDegrees : latDegrees;
  const double lo = (ewField[0] == 'W') ? -lonDegrees : lonDegrees;
  if (!std::isfinite(la) || !std::isfinite(lo)) {
    return false;
  }

  lat = la;
  lon = lo;
  ns = nsField[0];
  ew = ewField[0];
  return true;
}

// Decimal-DEGREES coordinate, used ONLY by AT+CGNSSINFO: some builds report the
// latitude/longitude as a plain decimal degree (for example "41.1234567")
// instead of ddmm.mmmmm. Bounded and strict: 1..3 whole digits, an explicit '.',
// 1..9 fraction digits; a SIGN is NOT accepted (the N/S and E/W markers carry
// the direction). Empty / non-digit / over-long / NaN / Inf / out-of-range is
// rejected. This does NOT change parseDdmm or AT+CGPSINFO.
bool parseDecimalDegrees(const std::string& s, int maxDegrees, double& out) {
  if (s.empty()) {
    return false;
  }
  const size_t dot = s.find('.');
  if (dot == std::string::npos) {
    return false;  // decimal degrees require an explicit '.'
  }
  const std::string intPart = s.substr(0, dot);
  const std::string fracPart = s.substr(dot + 1);
  if (intPart.empty() || intPart.size() > 3) {
    return false;
  }
  if (fracPart.empty() || fracPart.size() > 9) {
    return false;
  }
  if (!allDigits(intPart) || !allDigits(fracPart)) {
    return false;  // rejects a sign, a second '.', letters, spaces, NaN/Inf
  }
  int whole = 0;
  if (!toIntBounded(intPart, 3, whole)) {
    return false;
  }
  double value = static_cast<double>(whole);
  double scale = 1.0;
  for (size_t i = 0; i < fracPart.size(); ++i) {
    scale /= 10.0;
    value += static_cast<double>(fracPart[i] - '0') * scale;
  }
  if (!std::isfinite(value) || value < 0.0 ||
      value > static_cast<double>(maxDegrees)) {
    return false;
  }
  out = value;
  return true;
}

// Try a DECIMAL-DEGREES quartet at fields[i]. Both coordinates MUST parse as
// decimal degrees (the same form); a mixed ddmm/decimal pair is rejected.
bool tryQuartetAtDecimal(const std::vector<std::string>& f,
                         size_t i,
                         double& lat,
                         char& ns,
                         double& lon,
                         char& ew) {
  if (i + 3 >= f.size()) {
    return false;
  }
  const std::string& nsField = f[i + 1];
  const std::string& ewField = f[i + 3];
  if (nsField.size() != 1 || (nsField[0] != 'N' && nsField[0] != 'S')) {
    return false;
  }
  if (ewField.size() != 1 || (ewField[0] != 'E' && ewField[0] != 'W')) {
    return false;
  }
  double latDegrees = 0.0;
  double lonDegrees = 0.0;
  if (!parseDecimalDegrees(f[i], 90, latDegrees)) {
    return false;
  }
  if (!parseDecimalDegrees(f[i + 2], 180, lonDegrees)) {
    return false;
  }
  const double la = (nsField[0] == 'S') ? -latDegrees : latDegrees;
  const double lo = (ewField[0] == 'W') ? -lonDegrees : lonDegrees;
  if (!std::isfinite(la) || !std::isfinite(lo)) {
    return false;
  }
  lat = la;
  lon = lo;
  ns = nsField[0];
  ew = ewField[0];
  return true;
}

// Diagnostic-only classifier: WHY a coordinate field would be rejected. It
// mirrors parseDdmm's rules EXACTLY, but exposes NO value -- it only COUNTS the
// digits before/after the dot. Returns one of:
//   missing-coordinate / invalid-character / whole-digit-count /
//   fraction-digit-count / minutes-range / degrees-range / ok
std::string ddmmDiag(const std::string& field, size_t wholeDigits,
                     int maxDegrees) {
  if (field.empty()) {
    return "missing-coordinate";
  }
  size_t dots = 0;
  bool onlyDigitsAndDot = true;
  for (size_t i = 0; i < field.size(); ++i) {
    const char c = field[i];
    if (c == '.') {
      ++dots;
    } else if (c < '0' || c > '9') {
      onlyDigitsAndDot = false;
    }
  }
  if (!onlyDigitsAndDot || dots > 1) {
    return "invalid-character";
  }
  const size_t dot = field.find('.');
  if (dot == std::string::npos) {
    return "whole-digit-count";  // no decimal point -> cannot be ddmm.mmmm
  }
  const size_t before = dot;
  const size_t after = field.size() - dot - 1;
  if (before != wholeDigits) {
    return "whole-digit-count";
  }
  if (after == 0 || after > kMaxCoordinateFractionDigits) {
    return "fraction-digit-count";
  }
  int packed = 0;
  for (size_t i = 0; i < before; ++i) {
    packed = packed * 10 + (field[i] - '0');
  }
  const int degrees = packed / 100;
  const int minutesWhole = packed % 100;
  double minutes = static_cast<double>(minutesWhole);
  double scale = 1.0;
  for (size_t i = dot + 1; i < field.size(); ++i) {
    scale /= 10.0;
    minutes += static_cast<double>(field[i] - '0') * scale;
  }
  if (minutes >= 60.0) {
    return "minutes-range";
  }
  if (degrees > maxDegrees || (degrees == maxDegrees && minutes > 0.0)) {
    return "degrees-range";
  }
  return "ok";
}

}  // namespace

// ---------------------------------------------------------------------------
// Generic helpers
// ---------------------------------------------------------------------------

std::string trim(const std::string& s) {
  size_t begin = 0;
  size_t end = s.size();
  while (begin < end && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r' ||
                         s[begin] == '\n')) {
    ++begin;
  }
  while (end > begin &&
         (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' ||
          s[end - 1] == '\n')) {
    --end;
  }
  return s.substr(begin, end - begin);
}

bool findLine(const std::string& response, const char* token, std::string& outLine) {
  if (token == nullptr || token[0] == '\0') {
    return false;
  }
  size_t start = 0;
  while (start < response.size()) {
    size_t end = response.find('\n', start);
    if (end == std::string::npos) {
      end = response.size();
    }
    const std::string line = trim(response.substr(start, end - start));
    if (line.find(token) != std::string::npos) {
      outLine = line;
      return true;
    }
    start = end + 1;
  }
  return false;
}

size_t findLines(const std::string& response,
                 const char* token,
                 std::vector<std::string>& outLines) {
  outLines.clear();
  if (token == nullptr || token[0] == '\0') {
    return 0;
  }
  size_t start = 0;
  while (start < response.size()) {
    size_t end = response.find('\n', start);
    if (end == std::string::npos) {
      end = response.size();
    }
    const std::string line = trim(response.substr(start, end - start));
    if (line.find(token) != std::string::npos) {
      outLines.push_back(line);
    }
    start = end + 1;
  }
  return outLines.size();
}

std::vector<std::string> splitFields(const std::string& payload, char sep) {
  std::vector<std::string> out;
  std::string current;
  for (size_t i = 0; i < payload.size(); ++i) {
    if (payload[i] == sep) {
      out.push_back(current);
      current.clear();
    } else {
      current += payload[i];
    }
  }
  out.push_back(current);
  return out;
}

// ---------------------------------------------------------------------------
// IMEI
// ---------------------------------------------------------------------------

bool isImeiDigits(const std::string& s) {
  return s.size() == 15 && allDigits(s);
}

bool extractImei(const std::string& response, std::string& outImei) {
  static const char kPrefix[] = "+CGSN:";

  size_t start = 0;
  while (start < response.size()) {
    size_t end = response.find('\n', start);
    if (end == std::string::npos) {
      end = response.size();
    }
    std::string line = trim(response.substr(start, end - start));
    start = end + 1;

    if (line.empty()) {
      continue;
    }
    if (line.compare(0, sizeof(kPrefix) - 1, kPrefix) == 0) {
      line = trim(line.substr(sizeof(kPrefix) - 1));
    }
    if (isImeiDigits(line)) {
      outImei = line;
      return true;
    }
    // Anything else (short value, extra text, ...) is NOT accepted: a partial
    // or malformed IMEI must never be reported as a valid one.
  }

  outImei.clear();
  return false;
}

std::string maskIdentifier(const std::string& value) {
  std::string digits;
  digits.reserve(value.size());
  for (size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (c >= '0' && c <= '9') {
      digits += c;
    }
  }
  if (digits.size() <= 6) {
    return std::string("****");
  }
  std::string out;
  out.reserve(digits.size());
  for (size_t i = 0; i < digits.size(); ++i) {
    if (i < 4 || i >= digits.size() - 2) {
      out += digits[i];
    } else {
      out += '*';
    }
  }
  return out;
}

std::string redactLongDigitRuns(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  const size_t n = text.size();
  size_t i = 0;
  while (i < n) {
    if (text[i] >= '0' && text[i] <= '9') {
      size_t j = i;
      while (j < n && text[j] >= '0' && text[j] <= '9') {
        ++j;
      }
      const size_t runLength = j - i;
      // IMEI (15 digits) and IMEISV (16 digits) are the realistic leaks; the
      // 14..17 window also covers a stray leading/trailing digit.
      if (runLength >= 14 && runLength <= 17) {
        out += maskIdentifier(text.substr(i, runLength));
      } else {
        out.append(text, i, runLength);
      }
      i = j;
    } else {
      out += text[i];
      ++i;
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Network registration
// ---------------------------------------------------------------------------

const char* regStateText(RegState state) {
  switch (state) {
    case RegState::NotRegisteredNotSearching:
      return "not registered, not searching";
    case RegState::RegisteredHome:
      return "registered (home network)";
    case RegState::Searching:
      return "searching for operator";
    case RegState::Denied:
      return "registration denied";
    case RegState::UnknownValue:
      return "unknown (stat 4)";
    case RegState::RegisteredRoaming:
      return "registered (roaming)";
    case RegState::NotPresent:
      return "not reported";
  }
  return "not reported";
}

bool parseRegistration(const std::string& response,
                       const char* token,
                       Registration& out) {
  out = Registration();

  std::string line;
  if (!findLine(response, token, line)) {
    return false;  // token absent -> caller reports UNKNOWN, not "not registered"
  }
  out.present = true;

  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    out.detail = "missing ':' separator";
    return true;
  }

  std::string payload = trim(line.substr(colon + 1));
  if (payload.empty()) {
    out.detail = "empty payload";
    return true;
  }

  std::vector<std::string> fields = splitFields(payload, ',');
  for (size_t i = 0; i < fields.size(); ++i) {
    fields[i] = unquote(trim(fields[i]));
  }

  if (fields.size() < 2) {
    out.detail = "expected <n>,<stat> but got " + std::to_string(fields.size()) +
                 " field(s)";
    return true;
  }

  // Every numeric field goes through the bounded conversion: an over-long run
  // is REJECTED (the field keeps its documented "absent" sentinel) instead of
  // being wrapped by integer overflow and reported as some other number.
  int n = 0;
  if (!allDigits(fields[0])) {
    out.detail = "<n> is not numeric: '" + fields[0] + "'";
    return true;
  }
  if (!toIntBounded(fields[0], kMaxFlagDigits, n)) {
    out.detail = "<n> is over-long/unusable: '" + fields[0] + "'";
    return true;
  }
  out.n = n;

  if (!allDigits(fields[1])) {
    out.detail = "<stat> is not numeric: '" + fields[1] + "'";
    return true;
  }
  int stat = 0;
  if (!toIntBounded(fields[1], kMaxSmallFieldDigits, stat)) {
    out.detail = "<stat> is over-long/unusable: '" + fields[1] + "'";
    return true;
  }
  if (stat < 0 || stat > 5) {
    out.stat = stat;
    out.state = RegState::UnknownValue;
    out.detail = "<stat> out of the documented 0..5 range";
    return true;
  }

  out.stat = stat;
  out.state = static_cast<RegState>(stat);
  out.parsed = true;

  int tac = 0;
  if (fields.size() >= 3 && allDigits(fields[2]) &&
      toIntBounded(fields[2], kMaxSmallFieldDigits, tac)) {
    out.tac = tac;
  }
  int ci = 0;
  if (fields.size() >= 4 && allDigits(fields[3]) &&
      toIntBounded(fields[3], kMaxSmallFieldDigits, ci)) {
    out.ci = ci;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Signal quality
// ---------------------------------------------------------------------------

bool parseCsq(const std::string& response, Signal& out) {
  out = Signal();

  std::string line;
  if (!findLine(response, "+CSQ:", line)) {
    return false;
  }
  out.present = true;

  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    return true;
  }

  std::vector<std::string> fields = splitFields(trim(line.substr(colon + 1)), ',');
  for (size_t i = 0; i < fields.size(); ++i) {
    fields[i] = trim(fields[i]);
  }

  int rssi = 0;
  if (fields.empty() || !allDigits(fields[0]) ||
      !toIntBounded(fields[0], kMaxSmallFieldDigits, rssi)) {
    // Present but unusable (empty, non-numeric or over-long) -> UNKNOWN. An
    // over-long run is never wrapped into a plausible-looking RSSI.
    return true;
  }
  out.rssi = rssi;
  out.parsed = true;

  int ber = 0;
  if (fields.size() >= 2 && allDigits(fields[1]) &&
      toIntBounded(fields[1], kMaxSmallFieldDigits, ber)) {
    out.ber = ber;
  }

  if (out.rssi == 99) {
    // Documented "unknown" value. It says nothing about registration.
    out.unknown = true;
  } else if (out.rssi >= 0 && out.rssi <= 31) {
    out.dbm = -113 + 2 * out.rssi;
  } else {
    // Out-of-range value: do not invent a dBm figure.
    out.parsed = false;
    out.rssi = -1;
  }
  return true;
}

// ---------------------------------------------------------------------------
// GNSS
// ---------------------------------------------------------------------------

const char* gnssResultText(GnssResult result) {
  switch (result) {
    case GnssResult::Ok:
      return "valid fix";
    case GnssResult::NoFix:
      return "no fix (empty payload)";
    case GnssResult::Malformed:
      return "malformed data";
    case GnssResult::Missing:
      return "no +CGPSINFO line";
  }
  return "unknown";
}

GnssResult parseCgpsInfo(const std::string& response, GnssFix& out) {
  out = GnssFix();

  std::string line;
  if (!findLine(response, "+CGPSINFO:", line)) {
    out.reason = "no \"+CGPSINFO:\" line in the response";
    return GnssResult::Missing;
  }

  const size_t colon = line.find(':');
  std::string payload =
      (colon == std::string::npos) ? std::string() : trim(line.substr(colon + 1));

  std::vector<std::string> fields = splitFields(payload, ',');
  bool anyFieldPresent = false;
  for (size_t i = 0; i < fields.size(); ++i) {
    fields[i] = trim(fields[i]);
    if (!fields[i].empty()) {
      anyFieldPresent = true;
    }
  }

  // Documented "no fix" answer: "+CGPSINFO: ,,,,,,,,".
  if (!anyFieldPresent) {
    out.reason = "all fields empty -> no fix yet";
    return GnssResult::NoFix;
  }

  if (fields.size() < 4) {
    out.reason = "expected at least <lat>,<N/S>,<long>,<E/W> but got " +
                 std::to_string(fields.size()) + " field(s)";
    return GnssResult::Malformed;
  }

  const std::string& latField = fields[0];
  const std::string& nsField = fields[1];
  const std::string& lonField = fields[2];
  const std::string& ewField = fields[3];

  if (latField.empty() || lonField.empty()) {
    out.reason = "latitude/longitude missing while other fields are present";
    return GnssResult::Malformed;
  }

  if (nsField.size() != 1 || (nsField[0] != 'N' && nsField[0] != 'S')) {
    out.reason = "invalid N/S indicator: '" + nsField + "'";
    return GnssResult::Malformed;
  }
  if (ewField.size() != 1 || (ewField[0] != 'E' && ewField[0] != 'W')) {
    out.reason = "invalid E/W indicator: '" + ewField + "'";
    return GnssResult::Malformed;
  }

  std::string reason;
  double latDegrees = 0.0;
  double lonDegrees = 0.0;
  // Latitude is the documented "ddmm.mmmmmm" (EXACTLY 4 digits before the dot),
  // longitude "dddmm.mmmmmm" (EXACTLY 5). The 1..6 fraction cap and the generic,
  // coordinate-free rejection reason live inside parseDdmm.
  if (!parseDdmm(latField, kLatitudeWholeDigits, 90, latDegrees, reason)) {
    out.reason = reason;
    return GnssResult::Malformed;
  }
  if (!parseDdmm(lonField, kLongitudeWholeDigits, 180, lonDegrees, reason)) {
    out.reason = reason;
    return GnssResult::Malformed;
  }

  out.latitude = (nsField[0] == 'S') ? -latDegrees : latDegrees;
  out.longitude = (ewField[0] == 'W') ? -lonDegrees : lonDegrees;

  // Belt and braces: a non-finite coordinate is never a fix.
  if (!std::isfinite(out.latitude) || !std::isfinite(out.longitude)) {
    out.reason = "coordinate is not finite";
    return GnssResult::Malformed;
  }

  out.ns = nsField[0];
  out.ew = ewField[0];

  if (fields.size() > 4) {
    out.utcDate = fields[4];
  }
  if (fields.size() > 5) {
    out.utcTime = fields[5];
  }

  // Optional metric fields. They use a bounded, locale-independent rule instead
  // of atof(): an over-long run, a letter, "inf"/"nan" or an exponent is
  // REFUSED rather than silently accepted or turned into a huge number.
  //
  // Each field carries its own validity flag so that a missing, empty or
  // broken value is reported as "unknown" -- NEVER as a fabricated 0 -- and an
  // optional field never invalidates an otherwise valid position.
  double value = 0.0;
  if (fields.size() > 6 && !fields[6].empty() &&
      parseBoundedDouble(fields[6], value)) {
    // <alt> is MSL metres. Negative values (below sea level) are legitimate.
    out.altitude = value;
    out.altitudeValid = true;
  }
  if (fields.size() > 7 && !fields[7].empty() &&
      parseBoundedDouble(fields[7], value)) {
    // <speed> is documented in KNOTS (A76XX Series GNSS Application Note V1.03,
    // section 5.2, p.16-17; A76XX Series AT Command Manual V1.09, section
    // 24.2.11), so it is converted to km/h. Speed over ground cannot be
    // negative: a negative value is refused (flag stays false, value stays 0.0).
    if (value >= 0.0) {
      const double kmh = value * kKnotsToKmh;
      if (std::isfinite(kmh)) {
        out.speedKmh = kmh;
        out.speedValid = true;
      }
    }
  }
  if (fields.size() > 8 && !fields[8].empty() &&
      parseBoundedDouble(fields[8], value)) {
    // <course> is "Course. Degrees." in the manual, which publishes NO numeric
    // range, so no arbitrary range is invented: any finite value is accepted.
    out.courseDeg = value;
    out.courseValid = true;
  }

  out.valid = true;
  return GnssResult::Ok;
}

// ---------------------------------------------------------------------------
// GNSS (AT+CGNSSINFO)
// ---------------------------------------------------------------------------

CgnssInfo parseCgnssInfo(const std::string& response, bool keepFix) {
  CgnssInfo out;

  std::string line;
  if (!findLine(response, "+CGNSSINFO:", line)) {
    out.reason = "no \"+CGNSSINFO:\" line in the response";
    out.diag = "no-cgnssinfo-line";
    return out;
  }
  out.present = true;

  const size_t colon = line.find(':');
  const std::string payload =
      (colon == std::string::npos) ? std::string() : trim(line.substr(colon + 1));

  std::vector<std::string> fields = splitFields(payload, ',');
  bool anyFieldPresent = false;
  for (size_t i = 0; i < fields.size(); ++i) {
    std::string f = trim(fields[i]);
    // Some builds quote the fields; strip a single surrounding pair of quotes.
    if (f.size() >= 2 && f.front() == '"' && f.back() == '"') {
      f = trim(f.substr(1, f.size() - 2));
    }
    fields[i] = f;
    if (!f.empty()) {
      anyFieldPresent = true;
    }
  }

  out.fieldCount = static_cast<int>(fields.size());

  // Documented no-fix answer: every field empty.
  if (!anyFieldPresent) {
    out.allEmpty = true;
    out.reason = "all fields empty -> no fix yet";
    out.diag = "all-fields-empty";
    return out;
  }

  // The leading fields (mode / constellation satellite counts) vary, so scan
  // for the first valid position quartet. Leading integer counts can never be
  // mistaken for "ddmm.mmmm" (they carry no decimal point).
  double lat = 0.0;
  double lon = 0.0;
  char ns = 0;
  char ew = 0;
  size_t q = fields.size();
  int form = 0;  // 1 = ddmm.mmmmm (documented), 2 = decimal degrees
  for (size_t i = 0; i + 3 < fields.size(); ++i) {
    // ddmm.mmmmm FIRST (the documented form). A build that reports DECIMAL
    // DEGREES is tried SECOND -- and a pair is accepted ONLY when BOTH
    // coordinates parse in the SAME form (a mixed pair is never guessed).
    if (tryQuartetAt(fields, i, lat, ns, lon, ew)) {
      q = i;
      form = 1;
      break;
    }
    if (tryQuartetAtDecimal(fields, i, lat, ns, lon, ew)) {
      q = i;
      form = 2;
      break;
    }
  }
  if (q == fields.size()) {
    out.reason =
        "non-empty payload without a valid <lat>,<N/S>,<long>,<E/W> quartet";
    out.diag = "no-quartet";
    // Marker-ONLY candidate: locate <lat>,<N/S>,<long>,<E/W> by the SIGNS
    // BEFORE validating any coordinate number, then report the EXACT rule that
    // failed -- COUNTING digits only, never exposing a value.
    int cand = -1;
    for (size_t i = 0; i + 3 < fields.size(); ++i) {
      const std::string& a = fields[i + 1];
      const std::string& b = fields[i + 3];
      if (a.size() == 1 && (a[0] == 'N' || a[0] == 'S') && b.size() == 1 &&
          (b[0] == 'E' || b[0] == 'W')) {
        cand = static_cast<int>(i);
        break;
      }
    }
    out.candidateIndex = cand;
    if (cand < 0) {
      out.coordDiag = "invalid-marker";
    } else {
      const std::string& latF = fields[static_cast<size_t>(cand)];
      const std::string& lonF = fields[static_cast<size_t>(cand) + 2];
      std::string r = ddmmDiag(latF, kLatitudeWholeDigits, 90);
      const std::string* badField = &latF;
      const char* which = "lat";
      if (r == "ok") {
        r = ddmmDiag(lonF, kLongitudeWholeDigits, 180);
        badField = &lonF;
        which = "lon";
      }
      if (r == "ok") {
        out.coordDiag = "ok";
      } else {
        const std::string& f = *badField;
        const size_t dot = f.find('.');
        const size_t before = (dot == std::string::npos) ? f.size() : dot;
        const size_t after =
            (dot == std::string::npos) ? 0 : (f.size() - dot - 1);
        out.coordDiag = r + "(field=" + which + ",before=" +
                        std::to_string(before) + ",after=" +
                        std::to_string(after) + ")";
      }
    }
    return out;
  }
  out.fix = true;
  out.quartetIndex = static_cast<int>(q);

  // --- Quality extraction for the three documented A76XX layouts -----------
  const auto asInt = [](const std::string& s, int& v) -> bool {
    if (s.empty() || s.size() > 3) {
      return false;
    }
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] < '0' || s[i] > '9') {
        return false;
      }
    }
    v = 0;
    for (size_t i = 0; i < s.size(); ++i) {
      v = v * 10 + (s[i] - '0');
    }
    return true;
  };
  const auto asDop = [](const std::string& s, double& v) -> bool {
    if (s.empty() || !parseBoundedDouble(s, v)) {
      return false;
    }
    return v > 0.0 && v <= 50.0;
  };
  // A constellation SV count may be reported as an EMPTY field by some builds
  // (that constellation has no/unknown satellites in view). An empty count is
  // therefore "NOT REPORTED": it contributes NOTHING to the visible total but
  // must NOT discard an otherwise valid layout. A NON-empty count must still be
  // a valid, bounded, non-negative integer -- a decimal point, a sign, a
  // >3-digit run or letters are rejected. `reported` is true only when a value
  // was actually present (so the caller can tell "not reported" from "zero").
  const auto asCount = [&asInt](const std::string& s, int& v,
                                bool& reported) -> bool {
    if (s.empty()) {
      reported = false;
      v = 0;
      return true;
    }
    reported = true;
    return asInt(s, v);
  };

  // The layout is chosen by the QUARTET INDEX `q` -- the position of the already
  // VALIDATED <lat>,<N/S>,<long>,<E/W> quartet (both the N/S and the E/W marker
  // were checked by tryQuartetAt) -- and NEVER by the raw field count. The three
  // official A76XX layouts differ ONLY in how many constellation counts LEAD the
  // quartet:
  //   q == 3 : <mode>,<GPS>,<BDO>, <quartet>, <date>,<UTC>,<alt>,<speed>,
  //            <course>,<PDOP>,<HDOP>,<VDOP>,<valid-SVs>              (domestic)
  //   q == 4 : <mode>,<GPS>,<GLO>,<BDO>, <quartet>, ... ,<PDOP>,<HDOP>,
  //            <VDOP>                                                 (standard)
  //   q == 5 : <mode>,<GPS>,<BDO>,<GLO>,<GAL>, <quartet>, ... ,<PDOP>,
  //            <HDOP>,<VDOP>                                     (foreign/Galileo)
  // In every layout the DOP trio trails exactly FIVE fields after the quartet
  // (date, UTC-time, alt, speed, course), so PDOP/HDOP/VDOP sit at q+9/q+10/
  // q+11. A payload whose validated quartet does not sit at 3, 4 or 5 is NOT one
  // of the documented layouts: quality fields stay unrecognised (and a payload
  // for one layout can never satisfy another, because `q` is unique per layout).
  int mode = -1;
  const bool modeOk = asInt(fields[0], mode) && mode >= 0 && mode <= 3;
  const bool layoutOk = (q == 3 || q == 4 || q == 5) && fields.size() > q + 10;
  if (modeOk && layoutOk) {
    // Leading constellation counts. An EMPTY count is "not reported" and
    // contributes nothing; a NON-empty count must be a valid, bounded,
    // non-negative integer (otherwise the layout is rejected). The sum below is
    // the REPORTED / VISIBLE satellite total of the non-empty counts ONLY -- it
    // is NOT a "used" count, and an empty field is NOT asserted to be exactly
    // zero. If EVERY count is empty, nothing is reported and the quality is NOT
    // accepted.
    int gps = 0, glo = 0, bdo = 0, gal = 0;
    bool rep1 = false, rep2 = false, rep3 = false, rep4 = false;
    bool ok1 = false, ok2 = false, ok3 = false, ok4 = false;
    int satsVisible = -1;
    if (q == 3) {  // domestic: GPS, BEIDOU
      ok1 = asCount(fields[1], gps, rep1);
      ok2 = asCount(fields[2], bdo, rep2);
      satsVisible = gps + bdo;
    } else if (q == 4) {  // standard: GPS, GLONASS, BEIDOU
      ok1 = asCount(fields[1], gps, rep1);
      ok2 = asCount(fields[2], glo, rep2);
      ok3 = asCount(fields[3], bdo, rep3);
      satsVisible = gps + glo + bdo;
    } else {  // q == 5, foreign/Galileo: GPS, BEIDOU, GLONASS, GALILEO
      ok1 = asCount(fields[1], gps, rep1);
      ok2 = asCount(fields[2], bdo, rep2);
      ok3 = asCount(fields[3], glo, rep3);
      ok4 = asCount(fields[4], gal, rep4);
      satsVisible = gps + bdo + glo + gal;
    }
    bool countsOk = false;
    if (q == 3) {
      countsOk = ok1 && ok2;
    } else if (q == 4) {
      countsOk = ok1 && ok2 && ok3;
    } else {
      countsOk = ok1 && ok2 && ok3 && ok4;
    }
    // All counts empty -> nothing was reported -> do NOT accept the quality.
    const bool anyCount = rep1 || rep2 || rep3 || rep4;
    if (!anyCount) {
      countsOk = false;
    }

    // PDOP and HDOP are MANDATORY and must be positive bounded numbers; VDOP is
    // OPTIONAL and its absence/emptiness must NOT reject an otherwise usable
    // layout. `asDop` -> parseBoundedDouble rejects NaN/Inf, exponents and
    // malformed/over-long fields, so only a genuine positive DOP survives.
    double pd = 0.0, hd = 0.0, vd = 0.0;
    const bool dopOk = asDop(fields[q + 9], pd) && asDop(fields[q + 10], hd);
    // The MODE + satellite COUNTS are recognised INDEPENDENTLY of the DOP trio:
    // record them (and flag `countsParsed`) even when the DOPs are missing, so a
    // caller can report DopMissing while STILL preserving the parsed mode/count --
    // and so a missing DOP is never confused with an UNRECOGNISED layout. This
    // does NOT set `qualityParsed`, so the accept/reject gate is unchanged.
    if (countsOk) {
      int satsUsedCounts = satsVisible;
      if (q == 3 && fields.size() > q + 12) {
        int valid = 0;
        if (asInt(fields[q + 12], valid) && valid > 0) {
          satsUsedCounts = valid;
        }
      }
      out.countsParsed = true;
      out.fixMode = mode;
      out.satsUsed = satsUsedCounts;
    }
    if (countsOk && dopOk) {
      // Domestic layout: the trailing <valid-SVs> is the number actually USED.
      // Trust it ONLY when it is a sane positive integer; otherwise fall back to
      // the visible GPS + BEIDOU total.
      int satsUsed = satsVisible;
      if (q == 3 && fields.size() > q + 12) {
        int valid = 0;
        if (asInt(fields[q + 12], valid) && valid > 0) {
          satsUsed = valid;
        }
      }
      out.qualityParsed = true;
      out.dopParsed = true;
      out.fixMode = mode;
      out.satsUsed = satsUsed;
      out.pdop = pd;
      out.hdop = hd;
      out.vdop =
          (fields.size() > q + 11 && asDop(fields[q + 11], vd)) ? vd : 0.0;
      // OPT-IN: THIS one answer carried BOTH the validated position quartet and
      // a recognised quality layout, so the position and the quality may be
      // handed out together -- a caller never has to pair the position of one
      // command with the quality of another. The <date>,<utc> fields sit at
      // q+4/q+5 in every documented layout (the DOP trio trails exactly five
      // fields after the quartet). A build that reported no date/time leaves
      // `timePresent` false rather than inventing one.
      if (keepFix) {
        out.coordinateValid = true;
        out.latitude = lat;
        out.longitude = lon;
        out.coordForm = form;
        const std::string& dateField = fields[q + 4];
        const std::string& timeField = fields[q + 5];
        if (!dateField.empty() && !timeField.empty()) {
          out.timePresent = true;
          out.utcDate = dateField;
          out.utcTime = timeField;
        }
        // The OPTIONAL METRIC fields of THIS SAME answer, so a caller can pair the
        // position, the time, the quality, the speed and the course of ONE
        // measurement -- and never with the metrics of a different command. The
        // layout puts them at q+6 (<alt>), q+7 (<speed>) and q+8 (<course>); the
        // layout check above already guarantees those fields exist. <speed> uses
        // the SAME documented unit (KNOTS) and the SAME bounded conversion as the
        // +CGPSINFO <speed> field. An absent, empty or malformed field leaves its
        // flag FALSE: nothing is fabricated and nothing is substituted.
        double metric = 0.0;
        if (!fields[q + 6].empty() &&
            parseBoundedDouble(fields[q + 6], metric)) {
          out.altitudeM = metric;  // MSL metres (may be negative)
          out.altitudeValid = true;
        }
        if (!fields[q + 7].empty() &&
            parseBoundedDouble(fields[q + 7], metric) && metric >= 0.0) {
          const double kmh = metric * kKnotsToKmh;
          if (std::isfinite(kmh)) {
            out.speedKmh = kmh;
            out.speedValid = true;
          }
        }
        if (!fields[q + 8].empty() &&
            parseBoundedDouble(fields[q + 8], metric) && std::isfinite(metric)) {
          out.courseDeg = metric;
          out.courseValid = true;
        }
      }
      return out;
    }
    // Coordinate-free DIAGNOSTIC: which field rejected the layout (INDEX only).
    if (!countsOk) {
      if (!anyCount) {
        out.diag = "counts-all-empty";
      } else {
        int bad = -1;
        if (!ok1) {
          bad = 1;
        } else if (!ok2) {
          bad = 2;
        } else if (q >= 4 && !ok3) {
          bad = 3;
        } else if (q >= 5 && !ok4) {
          bad = 4;
        }
        out.diag = "count-rejected(idx=" + std::to_string(bad) + ")";
      }
    } else {
      // DOP trio not recognised: say WHICH of the two MANDATORY fields failed and
      // WHY, plus the value when it WAS a usable number. Coordinate-free and
      // bounded: indices, fixed status words and DOP values only (dimensionless,
      // never a metre accuracy) -- never the raw answer, coordinate or date.
      // REPORTING ONLY: the accept/reject decision above is untouched.
      // ONE classification per field, shared by the packed status (carried to the
      // Quality record) and the readable token (console only).
      const auto dopCode = [](const std::string& f, double& v) -> uint8_t {
        if (f.empty()) {
          return 2;  // empty
        }
        double raw = 0.0;
        if (!parseBoundedDouble(f, raw)) {
          return 3;  // non-numeric
        }
        if (!(raw > 0.0)) {
          return 4;  // not > 0
        }
        if (raw > 50.0) {
          return 5;  // above the sanity bound
        }
        v = raw;
        return 1;  // valid
      };
      double pv = 0.0, hv = 0.0;
      const uint8_t pc = dopCode(fields[q + 9], pv);
      const uint8_t hc = dopCode(fields[q + 10], hv);
      out.dopStatus = static_cast<uint8_t>((pc << 4) | hc);
      const auto dopText = [](uint8_t c, double v) -> std::string {
        switch (c) {
          case 1: return std::to_string(v);
          case 2: return "empty";
          case 3: return "nonnum";
          case 4: return "nonpos";
          case 5: return "gt50";
          default: return "unknown";
        }
      };
      out.diag = "dop-rejected(idx=" + std::to_string(q + 9) + "," +
                 std::to_string(q + 10) + ",pdop=" + dopText(pc, pv) +
                 ",hdop=" + dopText(hc, hv) + ")";
    }
  } else if (!modeOk) {
    out.diag = "mode-invalid";
  } else {
    out.diag = "layout-unsupported(q=" + std::to_string(q) + ")";
  }
  return out;
}

bool cgnssQualityAccepted(const CgnssInfo& info, int minFixMode, int minSats,
                          double maxHdop, double maxPdop, std::string& reason) {
  if (!info.qualityParsed) {
    reason = "quality fields not recognised in +CGNSSINFO";
    return false;
  }
  if (info.fixMode < minFixMode) {
    reason = "fix mode is not 3D";
    return false;
  }
  if (info.satsUsed < minSats) {
    reason = "too few satellites";
    return false;
  }
  if (!info.dopParsed) {
    reason = "DOP fields not recognised";
    return false;
  }
  if (info.hdop > maxHdop) {
    reason = "HDOP too high";
    return false;
  }
  if (info.pdop > maxPdop) {
    reason = "PDOP too high";
    return false;
  }
  reason = "quality accepted";
  return true;
}

// ---------------------------------------------------------------------------
// NMEA (streamed GGA / GSV / RMC)
// ---------------------------------------------------------------------------

// Record an IN-VIEW satellite into the FIXED table, keyed by (constellation,
// PRN). A satellite is recorded EVEN WHEN its C/N0 is empty/0 (in view but not
// "with signal"); a repeat entry only ever RAISES its stored C/N0. Bounded:
// never grows beyond NmeaSummary::kMaxTrackedSats.
void recordSat(NmeaSummary& summary,
               const std::string& constellation,
               int prn,
               int snr) {
  const char c0 = (constellation.size() >= 1) ? constellation[0] : '?';
  const char c1 = (constellation.size() >= 2) ? constellation[1] : '?';
  for (int k = 0; k < summary.trackedSatCount; ++k) {
    NmeaSummary::SatEntry& e = summary.sats[k];
    if (e.prn == prn && e.constellation[0] == c0 && e.constellation[1] == c1) {
      if (snr > e.bestSnr) {
        e.bestSnr = snr;  // keep the highest C/N0 seen for this satellite
      }
      return;
    }
  }
  if (summary.trackedSatCount >= static_cast<int>(NmeaSummary::kMaxTrackedSats)) {
    return;  // table full: stay bounded, never allocate
  }
  NmeaSummary::SatEntry& e = summary.sats[summary.trackedSatCount++];
  e.constellation[0] = c0;
  e.constellation[1] = c1;
  e.constellation[2] = '\0';
  e.prn = prn;
  e.bestSnr = snr;
}

// Derive EVERY reported satellite number from the ONE unique in-view table: the
// total, the per-constellation counts and the signal statistics. This is what
// makes GPS(5)+GLONASS(3) report a total of 8, prevents a repeated GSV cycle
// from inflating any count, and guarantees with-signal <= in-view.
void recomputeSatDerived(NmeaSummary& summary) {
  const int total = summary.trackedSatCount;
  int withSignal = 0;
  int gps = 0;
  int glonass = 0;
  int beidou = 0;
  int galileo = 0;
  int best = -1;
  int sum = 0;
  for (int k = 0; k < total; ++k) {
    const NmeaSummary::SatEntry& e = summary.sats[k];
    if (e.bestSnr > 0) {  // only satellites with a usable C/N0 count as "seen"
      ++withSignal;
      sum += e.bestSnr;
      if (e.bestSnr > best) {
        best = e.bestSnr;
      }
    }
    const char c0 = e.constellation[0];
    const char c1 = e.constellation[1];
    if (c0 == 'G' && c1 == 'P') {
      ++gps;
    } else if (c0 == 'G' && c1 == 'L') {
      ++glonass;
    } else if (c0 == 'B' && c1 == 'D') {  // GB and BD are normalised to "BD"
      ++beidou;
    } else if (c0 == 'G' && c1 == 'A') {
      ++galileo;
    }
  }

  summary.satellitesInViewValid = (total > 0);
  summary.satellitesInView = (total > 0) ? total : -1;
  summary.satellitesWithSignal = withSignal;
  summary.hasSignalData = (withSignal > 0);
  summary.maxSnrValid = (withSignal > 0);
  summary.maxSnr = (withSignal > 0) ? best : -1;
  summary.avgSnrValid = (withSignal > 0);
  summary.avgSnr = (withSignal > 0) ? (sum / withSignal) : -1;

  summary.gpsInViewValid = (gps > 0);
  summary.gpsInView = (gps > 0) ? gps : -1;
  summary.glonassInViewValid = (glonass > 0);
  summary.glonassInView = (glonass > 0) ? glonass : -1;
  summary.beidouInViewValid = (beidou > 0);
  summary.beidouInView = (beidou > 0) ? beidou : -1;
  summary.galileoInViewValid = (galileo > 0);
  summary.galileoInView = (galileo > 0) ? galileo : -1;
}

// XOR checksum of the characters between '$' and '*', compared with the two hex
// digits that follow '*'. Returns true only for a PRESENT and CORRECT checksum.
bool nmeaChecksumOk(const std::string& line, size_t star) {
  if (line.size() < star + 3) {
    return false;
  }
  unsigned char x = 0;
  for (size_t i = 1; i < star; ++i) {
    x ^= static_cast<unsigned char>(line[i]);
  }
  const auto hexVal = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  const int hi = hexVal(line[star + 1]);
  const int lo = hexVal(line[star + 2]);
  if (hi < 0 || lo < 0) {
    return false;
  }
  return static_cast<unsigned char>(hi * 16 + lo) == x;
}

void parseNmeaLine(const std::string& rawLine, NmeaSummary& summary) {
  const std::string line = trim(rawLine);
  if (line.size() < 6 || line[0] != '$') {
    return;  // not a plain NMEA sentence
  }

  // A "*hh" checksum that is PRESENT must be CORRECT: a wrong checksum rejects the
  // whole sentence. A sentence with no "*" is still processed (never silently
  // dropped), so builds/talkers that omit it keep working.
  const size_t star = line.find('*');
  if (star != std::string::npos) {
    if (star < 6 || !nmeaChecksumOk(line, star)) {
      ++summary.badChecksumCount;
      return;
    }
  }
  const std::string body = (star == std::string::npos) ? line : line.substr(0, star);

  // The talker is 2 chars after '$', so the sentence TYPE starts at index 3.
  const std::string type = body.substr(3, 3);
  if (type != "GGA" && type != "GSV" && type != "RMC" && type != "GSA") {
    return;
  }

  const std::vector<std::string> fields = splitFields(body, ',');
  if (type == "GGA") {
    summary.sawGga = true;
    ++summary.sentenceCount;
    if (fields.size() > 1) {
      const std::string utc = trim(fields[1]);
      if (utc.size() >= 6 && allDigits(utc.substr(0, 6))) {
        summary.ggaHasUtc = true;  // time-of-day only; NEVER treated as an epoch
      }
    }
    if (fields.size() > 7) {
      int quality = 0;
      const std::string q = trim(fields[6]);
      if (allDigits(q) && toIntBounded(q, kMaxSmallFieldDigits, quality) &&
          quality > 0) {
        summary.fix = true;
      }
      int used = 0;
      const std::string u = trim(fields[7]);
      if (allDigits(u) && toIntBounded(u, kMaxSmallFieldDigits, used)) {
        summary.satellitesUsed = used;
        summary.satellitesUsedValid = true;
      }
    }
    // <HDOP> (field 8): kept as its OWN value, never averaged with any other DOP.
    if (fields.size() > 8) {
      double hd = 0.0;
      const std::string h = trim(fields[8]);
      if (parseBoundedDouble(h, hd) && hd > 0.0 && hd <= 50.0) {
        summary.ggaHdopValid = true;
        summary.ggaHdop = hd;
      }
    }
    return;
  }

  if (type == "GSA") {
    // "$--GSA,<mode>,<fixType>,<sv x12>,<PDOP>,<HDOP>,<VDOP>[,<systemID>]".
    // Values are kept SEPARATE per talker/system -- NEVER merged or averaged.
    summary.sawGsa = true;
    ++summary.gsaSentenceCount;
    const std::string talker =
        (body.size() >= 5) ? body.substr(1, 2) : std::string();
    const std::string key = (talker == "GB") ? std::string("BD") : talker;

    int idx = -1;
    for (int i = 0; i < summary.gsaCount; ++i) {
      if (key == std::string(summary.gsa[i].talker)) {
        idx = i;
        break;
      }
    }
    if (idx < 0) {
      if (summary.gsaCount >= static_cast<int>(NmeaSummary::kMaxGsa)) {
        return;  // bounded: extra DISTINCT systems are ignored, never merged
      }
      idx = summary.gsaCount++;
      NmeaSummary::GsaEntry& ne = summary.gsa[idx];
      ne.talker[0] = key.size() > 0 ? key[0] : '\0';
      ne.talker[1] = key.size() > 1 ? key[1] : '\0';
      ne.talker[2] = '\0';
      ne.systemId = -1;
      ne.fixTypeValid = false;
      ne.fixType = -1;
      ne.pdopValid = false; ne.pdop = 0.0;
      ne.hdopValid = false; ne.hdop = 0.0;
      ne.vdopValid = false; ne.vdop = 0.0;
    }
    NmeaSummary::GsaEntry& g = summary.gsa[idx];

    if (fields.size() > 2) {
      const std::string ft = trim(fields[2]);
      if (ft.size() == 1 && ft[0] >= '1' && ft[0] <= '3') {
        g.fixTypeValid = true;
        g.fixType = ft[0] - '0';
      }
    }
    double v = 0.0;
    if (fields.size() > 15) {
      const std::string pd = trim(fields[15]);
      if (parseBoundedDouble(pd, v) && v > 0.0 && v <= 50.0) {
        g.pdopValid = true; g.pdop = v;
      }
    }
    if (fields.size() > 16) {
      const std::string hd = trim(fields[16]);
      if (parseBoundedDouble(hd, v) && v > 0.0 && v <= 50.0) {
        g.hdopValid = true; g.hdop = v;
      }
    }
    if (fields.size() > 17) {
      const std::string vd = trim(fields[17]);
      if (parseBoundedDouble(vd, v) && v > 0.0 && v <= 50.0) {
        g.vdopValid = true; g.vdop = v;
      }
    }
    // OPTIONAL NMEA 4.1 system-ID is the LAST field, AFTER VDOP.
    if (fields.size() > 18) {
      const std::string sid = trim(fields[18]);
      if (sid.size() == 1 && sid[0] >= '1' && sid[0] <= '6') {
        g.systemId = sid[0] - '0';
      }
    }
    return;
  }

  if (type == "GSV") {
    summary.sawGsv = true;
    ++summary.sentenceCount;

    // Talker prefix: GP = GPS, GL = GLONASS, GB/BD = BeiDou, GA = Galileo.
    const std::string talker = (body.size() >= 5) ? body.substr(1, 2) : std::string();
    // Normalise the two BeiDou talkers to one constellation key so the same PRN is
    // never double-counted as BeiDou.
    const std::string constellation = (talker == "GB") ? std::string("BD") : talker;

    // Satellite blocks from field 4: <prn>,<elev>,<azim>,<snr> repeated. <snr> is
    // the C/N0 in dBHz (empty/0 = in view but NO usable signal). EVERY valid PRN
    // is recorded, so a signal-less satellite still counts as in view; the total,
    // the per-constellation counts and the signal numbers are ALL derived from
    // this one bounded table (see recomputeSatDerived), so a repeated GSV cycle
    // cannot inflate any count and with-signal can never exceed in-view.
    for (size_t i = 4; i + 3 < fields.size(); i += 4) {
      const std::string prnField = trim(fields[i]);
      const std::string snrField = trim(fields[i + 3]);
      int prn = 0;
      if (!allDigits(prnField) ||
          !toIntBounded(prnField, kMaxSmallFieldDigits, prn) || prn <= 0) {
        continue;  // no usable satellite identity
      }
      int snr = 0;
      if (!(allDigits(snrField) &&
            toIntBounded(snrField, kMaxSmallFieldDigits, snr) && snr > 0 &&
            snr <= 99)) {  // documented C/N0 range is 0..99 dBHz
        snr = 0;  // empty/0/out-of-range C/N0: in view, but not a signal
      }
      recordSat(summary, constellation, prn, snr);
    }

    recomputeSatDerived(summary);
    return;
  }

  // RMC: field 2 is the status, 'A' = active/valid, 'V' = void.
  summary.sawRmc = true;
  ++summary.sentenceCount;
  if (fields.size() > 2) {
    const std::string status = trim(fields[2]);
    if (status.size() == 1 && status[0] == 'A') {
      summary.fix = true;
    }
  }
}

NmeaSummary parseNmea(const std::string& text) {
  NmeaSummary summary;
  size_t start = 0;
  const size_t n = text.size();
  while (start < n) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      end = n;
    }
    parseNmeaLine(text.substr(start, end - start), summary);
    start = end + 1;
  }
  return summary;
}

// ---------------------------------------------------------------------------
// Bounded GNSS fix-retry schedule
// ---------------------------------------------------------------------------

bool planFixRetry(const FixRetryPlan& plan,
                  uint8_t completedRounds,
                  uint32_t elapsedMs,
                  uint32_t& waitMs) {
  waitMs = 0;
  if (completedRounds >= plan.maxRounds) {
    return false;  // hard round cap reached
  }
  if (elapsedMs >= plan.budgetMs) {
    return false;  // total time budget reached
  }
  const uint32_t remaining = plan.budgetMs - elapsedMs;
  waitMs = (plan.intervalMs < remaining) ? plan.intervalMs : remaining;
  return true;
}

// ---------------------------------------------------------------------------
// GNSS power state (AT+CGNSSPWR?)
// ---------------------------------------------------------------------------

GnssPowerState parseGnssPowerState(const std::string& response) {
  std::string line;
  if (!findLine(response, "+CGNSSPWR:", line)) {
    return GnssPowerState::Unknown;  // no power-state line at all
  }
  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    return GnssPowerState::Unknown;
  }
  const std::string payload = trim(line.substr(colon + 1));
  if (payload.empty()) {
    return GnssPowerState::Unknown;
  }
  const std::vector<std::string> fields = splitFields(payload, ',');
  // Accept the documented single-field form and the extended 2..4-field form
  // only; any other shape is not a documented power answer -> UNKNOWN.
  if (fields.empty() || fields.size() > 4) {
    return GnssPowerState::Unknown;
  }
  // ONLY the first field is the power status; the later fields are ignored.
  const std::string first = trim(fields[0]);
  if (first == "1") {
    return GnssPowerState::On;
  }
  if (first == "0") {
    return GnssPowerState::Off;
  }
  return GnssPowerState::Unknown;  // empty / non-numeric / outside 0..1
}

// ---------------------------------------------------------------------------
// Packet-data attach state (AT+CGATT?)
// ---------------------------------------------------------------------------

AttachState parseCgatt(const std::string& response) {
  std::string line;
  if (!findLine(response, "+CGATT:", line)) {
    return AttachState::Unknown;  // no attach-state line at all
  }
  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    return AttachState::Unknown;
  }
  const std::string payload = trim(line.substr(colon + 1));
  if (payload.empty()) {
    return AttachState::Unknown;
  }
  // Only the FIRST comma field is the attach state; any extra fields are ignored.
  const std::vector<std::string> fields = splitFields(payload, ',');
  const std::string first = trim(fields[0]);
  if (first == "1") {
    return AttachState::Attached;
  }
  if (first == "0") {
    return AttachState::Detached;
  }
  return AttachState::Unknown;  // empty / non-numeric / outside 0..1
}

// ---------------------------------------------------------------------------
// PDP contexts (AT+CGDCONT?) -- READ-ONLY
// ---------------------------------------------------------------------------

bool parseCgdcont(const std::string& response, PdpContexts& out) {
  out = PdpContexts();

  std::vector<std::string> lines;
  if (findLines(response, "+CGDCONT:", lines) == 0) {
    out.detail = "no \"+CGDCONT:\" line in the response";
    return false;  // token absent -> caller reports UNKNOWN, not "no contexts"
  }
  out.present = true;

  for (size_t li = 0; li < lines.size(); ++li) {
    const std::string& line = lines[li];
    const size_t colon = line.find(':');
    if (colon == std::string::npos) {
      out.detail = "missing ':' separator";
      continue;
    }
    const std::string payload = trim(line.substr(colon + 1));
    if (payload.empty()) {
      out.detail = "empty payload";
      continue;
    }
    const std::vector<std::string> raw = splitFields(payload, ',');
    if (raw.size() < 3) {
      out.detail = "expected <cid>,\"<PDP_type>\",\"<APN>\" but got " +
                   std::to_string(raw.size()) + " field(s)";
      continue;
    }

    PdpContext ctx;
    const std::string cidField = unquote(trim(raw[0]));
    int cid = 0;
    // Bounded numeric conversion: an over-long/non-numeric <cid> is REJECTED
    // (cid stays -1, parsed stays false), never wrapped into a plausible value.
    if (!allDigits(cidField) || !toIntBounded(cidField, kMaxSmallFieldDigits, cid)) {
      out.detail = "<cid> is not numeric: '" + cidField + "'";
      out.items.push_back(ctx);
      continue;
    }
    ctx.cid = cid;
    ctx.pdpType = unquote(trim(raw[1]));
    // The APN VALUE is deliberately NOT retained: only its PRESENCE is kept, so
    // the value itself can never leak through the parser output.
    ctx.apnPresent = !unquote(trim(raw[2])).empty();
    ctx.parsed = !ctx.pdpType.empty();
    if (!ctx.parsed) {
      out.detail = "missing PDP type";
    }
    out.items.push_back(ctx);
  }
  return true;
}

// ---------------------------------------------------------------------------
// PDP context activation (AT+CGACT?) -- READ-ONLY
// ---------------------------------------------------------------------------

bool parseCgact(const std::string& response, PdpActivations& out) {
  out = PdpActivations();

  std::vector<std::string> lines;
  if (findLines(response, "+CGACT:", lines) == 0) {
    out.detail = "no \"+CGACT:\" line in the response";
    return false;  // token absent -> caller reports UNKNOWN
  }
  out.present = true;

  for (size_t li = 0; li < lines.size(); ++li) {
    const std::string& line = lines[li];
    const size_t colon = line.find(':');
    if (colon == std::string::npos) {
      out.detail = "missing ':' separator";
      continue;
    }
    const std::string payload = trim(line.substr(colon + 1));
    if (payload.empty()) {
      out.detail = "empty payload";
      continue;
    }
    const std::vector<std::string> raw = splitFields(payload, ',');
    if (raw.size() < 2) {
      out.detail = "expected <cid>,<state> but got " + std::to_string(raw.size()) +
                   " field(s)";
      continue;
    }

    PdpActivation act;
    const std::string cidField = unquote(trim(raw[0]));
    int cid = 0;
    if (!allDigits(cidField) || !toIntBounded(cidField, kMaxSmallFieldDigits, cid)) {
      out.detail = "<cid> is not numeric: '" + cidField + "'";
      out.items.push_back(act);
      continue;
    }
    act.cid = cid;

    const std::string stateField = unquote(trim(raw[1]));
    int state = 0;
    if (allDigits(stateField) &&
        toIntBounded(stateField, kMaxSmallFieldDigits, state) && state >= 0 &&
        state <= 1) {
      act.state = state;
      act.parsed = true;
    } else {
      out.detail = "<state> is not 0/1: '" + stateField + "'";
    }
    out.items.push_back(act);
  }
  return true;
}

// ---------------------------------------------------------------------------
// Data context state (AT+CNACT?) -- optional build, READ-ONLY
// ---------------------------------------------------------------------------

bool parseCnact(const std::string& response, DataContexts& out) {
  out = DataContexts();

  std::vector<std::string> lines;
  if (findLines(response, "+CNACT:", lines) == 0) {
    out.detail = "no \"+CNACT:\" line in the response (command may be unsupported)";
    return false;  // token absent -> caller reports support/state UNKNOWN
  }
  out.present = true;

  for (size_t li = 0; li < lines.size(); ++li) {
    const std::string& line = lines[li];
    const size_t colon = line.find(':');
    if (colon == std::string::npos) {
      out.detail = "missing ':' separator";
      continue;
    }
    const std::string payload = trim(line.substr(colon + 1));
    if (payload.empty()) {
      out.detail = "empty payload";
      continue;
    }
    const std::vector<std::string> raw = splitFields(payload, ',');
    if (raw.size() < 2) {
      out.detail = "expected <cid>,<state>[,<ip>] but got " +
                   std::to_string(raw.size()) + " field(s)";
      continue;
    }

    DataContext ctx;
    const std::string cidField = unquote(trim(raw[0]));
    int cid = 0;
    if (!allDigits(cidField) || !toIntBounded(cidField, kMaxSmallFieldDigits, cid)) {
      out.detail = "<cid> is not numeric: '" + cidField + "'";
      out.items.push_back(ctx);
      continue;
    }
    ctx.cid = cid;

    const std::string stateField = unquote(trim(raw[1]));
    int state = 0;
    if (allDigits(stateField) &&
        toIntBounded(stateField, kMaxSmallFieldDigits, state) && state >= 0 &&
        state <= 1) {
      ctx.state = state;
      ctx.stateParsed = true;
      ctx.parsed = true;
    } else {
      out.detail = "<state> is not 0/1: '" + stateField + "'";
    }

    // An address field may follow. Its VALUE is never retained -- only the fact
    // that a non-zero address was reported is recorded, so no IP can leak.
    if (raw.size() >= 3) {
      const std::string ip = unquote(trim(raw[2]));
      if (!ip.empty() && ip != "0.0.0.0" && ip != "::") {
        ctx.ipPresent = true;
      }
    }
    out.items.push_back(ctx);
  }
  return true;
}

// ---------------------------------------------------------------------------
// Privacy helpers for the packet-data checks
// ---------------------------------------------------------------------------

std::string maskApn(const std::string& apn) {
  // A non-empty APN collapses to a FIXED token: neither the value nor its
  // length is revealed. An empty APN stays empty (no APN defined).
  return trim(apn).empty() ? std::string() : std::string("***");
}

std::string maskIpAddress(const std::string& ip) {
  const std::string t = trim(ip);
  // The documented "no address" sentinels stay empty; a real address becomes a
  // fixed, non-reversible token.
  if (t.empty() || t == "0.0.0.0" || t == "::") {
    return std::string();
  }
  return std::string("***");
}

namespace {

// True when s[begin,end) is 1..3 digits with a value <= 255 (one IPv4 octet).
bool isIpv4Octet(const std::string& s, size_t begin, size_t end) {
  const size_t len = end - begin;
  if (len < 1 || len > 3) {
    return false;
  }
  int value = 0;
  for (size_t i = begin; i < end; ++i) {
    if (s[i] < '0' || s[i] > '9') {
      return false;
    }
    value = value * 10 + (s[i] - '0');
  }
  return value <= 255;
}

}  // namespace

std::string redactIpAddresses(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  const size_t n = text.size();
  size_t i = 0;
  while (i < n) {
    // A match may only START on a digit that is not preceded by another digit,
    // so a partial match inside a longer run is never produced.
    const bool startsNumber =
        text[i] >= '0' && text[i] <= '9' &&
        (i == 0 || text[i - 1] < '0' || text[i - 1] > '9');
    if (!startsNumber) {
      out += text[i];
      ++i;
      continue;
    }

    // Try to match exactly four dotted octets (a.b.c.d) starting at i.
    size_t pos = i;
    bool matched = true;
    for (int octet = 0; octet < 4; ++octet) {
      const size_t groupStart = pos;
      while (pos < n && text[pos] >= '0' && text[pos] <= '9') {
        ++pos;
      }
      if (!isIpv4Octet(text, groupStart, pos)) {
        matched = false;
        break;
      }
      if (octet < 3) {
        if (pos >= n || text[pos] != '.') {
          matched = false;
          break;
        }
        ++pos;  // consume the '.'
      }
    }
    // Reject a partial match that is really the start of a longer number.
    if (matched && pos < n && text[pos] >= '0' && text[pos] <= '9') {
      matched = false;
    }

    if (matched) {
      out += "***.***.***.***";
      i = pos;
    } else {
      out += text[i];
      ++i;
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// HTTP action URC (AT+HTTPACTION) -- READ-ONLY
// ---------------------------------------------------------------------------

bool parseHttpAction(const std::string& response, HttpAction& out) {
  out = HttpAction();

  std::string line;
  if (!findLine(response, "+HTTPACTION:", line)) {
    out.detail = "no \"+HTTPACTION:\" line in the response";
    return false;  // URC absent -> caller reports UNKNOWN / timeout
  }
  out.present = true;

  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    out.detail = "missing ':' separator";
    return true;
  }
  const std::string payload = trim(line.substr(colon + 1));
  if (payload.empty()) {
    out.detail = "empty payload";
    return true;
  }
  const std::vector<std::string> raw = splitFields(payload, ',');
  if (raw.size() < 3) {
    out.detail = "expected <method>,<status>,<datalen> but got " +
                 std::to_string(raw.size()) + " field(s)";
    return true;
  }

  // All three fields go through the bounded conversion: an over-long or
  // non-numeric field is REJECTED (kept at its -1 sentinel), never wrapped into
  // a plausible-looking value.
  int method = 0;
  const std::string methodField = unquote(trim(raw[0]));
  if (!allDigits(methodField) ||
      !toIntBounded(methodField, kMaxSmallFieldDigits, method)) {
    out.detail = "<method> is not numeric: '" + methodField + "'";
    return true;
  }

  int status = 0;
  const std::string statusField = unquote(trim(raw[1]));
  if (!allDigits(statusField) ||
      !toIntBounded(statusField, kMaxSmallFieldDigits, status)) {
    out.detail = "<status> is not numeric: '" + statusField + "'";
    return true;
  }

  int datalen = 0;
  const std::string datalenField = unquote(trim(raw[2]));
  if (!allDigits(datalenField) ||
      !toIntBounded(datalenField, kMaxSmallFieldDigits, datalen)) {
    out.detail = "<datalen> is not numeric: '" + datalenField + "'";
    return true;
  }

  out.method = method;
  out.status = status;
  out.datalen = datalen;
  out.parsed = true;
  return true;
}

// ---------------------------------------------------------------------------
// TLS / certificate READ-ONLY query parsers (A76XX AT manual, chapter 19)
// ---------------------------------------------------------------------------

namespace {

// Bounded, digits-only conversion of one (possibly quoted) field. Reuses the
// shared caps so an over-long or non-numeric value is REJECTED rather than
// wrapped into a plausible-looking number.
bool numericField(const std::string& field, int& out) {
  const std::string v = unquote(trim(field));
  return allDigits(v) && toIntBounded(v, kMaxSmallFieldDigits, out);
}

}  // namespace

bool parseCsslcfg(const std::string& response, CsslcfgContext& out) {
  out = CsslcfgContext();

  std::string line;
  if (!findLine(response, "+CSSLCFG:", line)) {
    out.detail = "no \"+CSSLCFG:\" line in the response";
    return false;  // absent -> the caller reports UNKNOWN
  }
  out.present = true;

  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    out.detail = "missing ':' separator";
    return true;
  }
  const std::string payload = trim(line.substr(colon + 1));
  if (payload.empty()) {
    out.detail = "empty payload";
    return true;
  }

  // Documented answer: 10 comma-separated fields (see parsers.h).
  const std::vector<std::string> f = splitFields(payload, ',');
  if (f.size() < 10) {
    out.detail = "expected 10 fields but got " + std::to_string(f.size());
    return true;
  }

  int index = 0;
  if (!numericField(f[0], index)) {
    out.detail = "<ssl_ctx_index> is not numeric: '" + unquote(trim(f[0])) + "'";
    return true;
  }
  out.index = index;

  int version = 0;
  int auth = 0;
  int ignoreLt = 0;
  int negTime = 0;
  int sni = 0;
  if (!numericField(f[1], version) || !numericField(f[2], auth) ||
      !numericField(f[3], ignoreLt) || !numericField(f[4], negTime) ||
      !numericField(f[9], sni)) {
    out.detail = "one of the numeric TLS fields is invalid";
    return true;  // parsed stays false; the caller reports UNKNOWN
  }

  out.sslversion = version;
  out.authmode = auth;
  out.ignorelocaltime = ignoreLt;
  out.negotiatetime = negTime;
  out.caFile = unquote(trim(f[5]));
  out.clientCertFile = unquote(trim(f[6]));
  out.clientKeyFile = unquote(trim(f[7]));
  out.passwordFile = unquote(trim(f[8]));
  out.enableSni = sni;
  out.parsed = true;
  return true;
}

bool parseCclk(const std::string& response, ModemClock& out) {
  out = ModemClock();

  std::string line;
  if (!findLine(response, "+CCLK:", line)) {
    out.detail = "no \"+CCLK:\" line in the response";
    return false;
  }
  out.present = true;

  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    out.detail = "missing ':' separator";
    return true;
  }
  out.clock = unquote(trim(line.substr(colon + 1)));
  if (out.clock.empty()) {
    out.detail = "empty payload";
    return true;
  }

  // Validate the documented "yy/MM/dd,hh:mm:ss+zz" form position by position,
  // so a partial/garbled answer is never reported as a valid clock.
  const std::string& c = out.clock;
  const bool ok =
      c.size() == 20 && allDigits(c.substr(0, 2)) && c[2] == '/' &&
      allDigits(c.substr(3, 2)) && c[5] == '/' && allDigits(c.substr(6, 2)) &&
      c[8] == ',' && allDigits(c.substr(9, 2)) && c[11] == ':' &&
      allDigits(c.substr(12, 2)) && c[14] == ':' && allDigits(c.substr(15, 2)) &&
      (c[17] == '+' || c[17] == '-') && allDigits(c.substr(18, 2));
  if (!ok) {
    out.detail = "not in the documented yy/MM/dd,hh:mm:ss+zz form";
    return true;
  }
  out.parsed = true;

  // HEURISTIC ONLY: SIMCom modules report a default of year 80 and 00:00:00
  // before the clock has ever been set. A hint, never a proof.
  out.looksUnset = (c.substr(0, 2) == "80" && c.substr(9, 8) == "00:00:00");
  return true;
}

bool parseCertList(const std::string& response, CertList& out) {
  out = CertList();

  std::vector<std::string> lines;
  const size_t n = findLines(response, "+CCERTLIST:", lines);
  if (n == 0) {
    out.detail = "no \"+CCERTLIST:\" line (an empty list, or the command failed)";
    return false;
  }
  out.lineCount = n;

  bool allOk = true;
  for (size_t i = 0; i < lines.size(); ++i) {
    const size_t colon = lines[i].find(':');
    if (colon == std::string::npos) {
      allOk = false;
      continue;
    }
    const std::string name = unquote(trim(lines[i].substr(colon + 1)));
    if (name.empty()) {
      allOk = false;
      continue;
    }
    out.files.push_back(name);
  }
  out.wellFormed = allOk && out.files.size() == n;
  return true;
}

const char* sslVersionText(int v) {
  switch (v) {
    case 0:
      return "SSL3.0";
    case 1:
      return "TLS1.0";
    case 2:
      return "TLS1.1";
    case 3:
      return "TLS1.2";
    case 4:
      return "All (SSL3.0..TLS1.2)";
    default:
      return "unknown";
  }
}

const char* sslAuthModeText(int m) {
  switch (m) {
    case 0:
      return "none (no certificate verification)";
    case 1:
      return "server (root CA required)";
    case 2:
      return "server+client";
    case 3:
      return "client";
    default:
      return "unknown";
  }
}

// ---------------------------------------------------------------------------
// GNSS antenna / configuration READ-ONLY query parsers
// ---------------------------------------------------------------------------

SwitchState parseSwitchValue(const std::string& response, const char* token) {
  std::string line;
  if (!findLine(response, token, line)) {
    return SwitchState::Unknown;  // no line at all
  }
  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    return SwitchState::Unknown;
  }
  const std::string payload = trim(line.substr(colon + 1));
  if (payload.empty()) {
    return SwitchState::Unknown;
  }
  const std::vector<std::string> fields = splitFields(payload, ',');
  const std::string first = unquote(trim(fields[0]));
  if (first == "1") {
    return SwitchState::On;
  }
  if (first == "0") {
    return SwitchState::Off;
  }
  return SwitchState::Unknown;  // empty / non-numeric / outside 0..1
}

UrcInt parseUrcInt(const std::string& response, const char* token) {
  UrcInt out;
  std::string line;
  if (!findLine(response, token, line)) {
    out.detail = "line not found";
    return out;  // present stays false
  }
  out.present = true;
  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    out.detail = "missing ':' separator";
    return out;
  }
  const std::string payload = trim(line.substr(colon + 1));
  if (payload.empty()) {
    out.detail = "empty payload";
    return out;
  }
  const std::vector<std::string> fields = splitFields(payload, ',');
  const std::string first = unquote(trim(fields[0]));
  int value = 0;
  if (!allDigits(first) || !toIntBounded(first, kMaxSmallFieldDigits, value)) {
    out.detail = "first field is not numeric: '" + first + "'";
    return out;  // parsed stays false; value stays -1
  }
  out.value = value;
  out.parsed = true;
  return out;
}

UrcText parseUrcText(const std::string& response, const char* token) {
  UrcText out;
  std::string line;
  if (!findLine(response, token, line)) {
    out.detail = "line not found";
    return out;  // present stays false
  }
  out.present = true;
  const size_t colon = line.find(':');
  if (colon == std::string::npos) {
    out.detail = "missing ':' separator";
    return out;
  }
  out.text = unquote(trim(line.substr(colon + 1)));
  if (out.text.empty()) {
    out.detail = "empty payload";
  }
  return out;
}

// ---------------------------------------------------------------------------
// Bounded GNSS ready flow
// ---------------------------------------------------------------------------

const char* gnssReadyActionText(GnssReadyAction action) {
  switch (action) {
    case GnssReadyAction::QueryPowerState:
      return "query power state";
    case GnssReadyAction::SendPowerOn:
      return "power on (AT+CGNSSPWR=1)";
    case GnssReadyAction::WaitReady:
      return "wait for +CGNSSPWR: READY!";
    case GnssReadyAction::ProbeFixQueries:
      return "probe fix queries (AT+CGPSINFO/AT+CGNSSINFO)";
    case GnssReadyAction::SendPowerOff:
      return "recovery: power off (AT+CGNSSPWR=0)";
    case GnssReadyAction::ConfirmPowerOff:
      return "recovery: confirm OFF (AT+CGNSSPWR?)";
    case GnssReadyAction::SendPowerOnAgain:
      return "recovery: power on again (AT+CGNSSPWR=1)";
    case GnssReadyAction::WaitReadyAgain:
      return "recovery: wait for +CGNSSPWR: READY!";
    case GnssReadyAction::Done:
      return "done (ready)";
    case GnssReadyAction::GiveUp:
      return "give up (UNKNOWN)";
  }
  return "?";
}

GnssReadyFlow::GnssReadyFlow(const GnssReadyPlan& plan) : _plan(plan) {}

void GnssReadyFlow::finish(GnssReadyResult result, GnssReadyReason reason) {
  _result = result;
  _reason = reason;
  _state = State::Finished;
  _action = (result == GnssReadyResult::Ready) ? GnssReadyAction::Done
                                               : GnssReadyAction::GiveUp;
}

void GnssReadyFlow::beginProbe() {
  _action = GnssReadyAction::ProbeFixQueries;
  _state = State::Probing;
}

void GnssReadyFlow::feedPowerState(GnssPowerState state) {
  if (_state == State::AwaitInitialPower) {
    _initialState = state;
    // VERIFIED power evidence: a read-back ON is the module's own statement that
    // the engine is powered. Together with the READY URC / an ACCEPTED power-on it
    // is what may certify readiness later -- a well-formed position answer is not.
    _powerConfirmedOn = (state == GnssPowerState::On);
    // Power on only when the engine is not already ON, and only ONCE: a redundant
    // AT+CGNSSPWR=1 must never be piled on top of one already sent.
    if (state != GnssPowerState::On && !_powerOnSent) {
      _powerOnSent = true;  // recorded as sent; the outcome arrives via feedPowerOn()
      _action = GnssReadyAction::SendPowerOn;
      _state = State::AwaitPowerOn;
    } else {
      _action = GnssReadyAction::WaitReady;
      _state = State::AwaitReady;
    }
    return;
  }

  if (_state == State::AwaitOffConfirm) {
    if (state == GnssPowerState::Off) {
      // OFF is CONFIRMED: the earlier ON evidence is STALE and must NOT survive the
      // power-cycle. Only an ACCEPTED re-power (or a fresh read-back ON) restores it.
      _powerConfirmedOn = false;
      _action = GnssReadyAction::SendPowerOnAgain;
      _state = State::AwaitPowerOnAgain;
      return;
    }
    // OFF not observed yet (still ON, or unreadable): re-query, but only within
    // the hard attempt cap, then give up rather than loop.
    ++_offConfirmAttempts;
    if (_offConfirmAttempts < _plan.maxOffConfirmAttempts) {
      _action = GnssReadyAction::ConfirmPowerOff;
      return;  // state stays AwaitOffConfirm
    }
    finish(GnssReadyResult::Unknown, GnssReadyReason::None);
    return;
  }
  // Any other state: ignore (the caller only feeds the result of the action it
  // was given, so a stray feed cannot corrupt the sequence).
}

void GnssReadyFlow::feedPowerOn(GnssCmdOutcome outcome) {
  if (_state != State::AwaitPowerOn && _state != State::AwaitPowerOnAgain) {
    return;
  }
  _powerOnSent = true;
  if (outcome == GnssCmdOutcome::Accepted) {
    // "Accepted" is boot/power EVIDENCE (a required precondition), never readiness
    // on its own: only the READY URC, or a well-formed fix answer TOGETHER with
    // this evidence, can certify the engine.
    _powerOnAccepted = true;
    _powerConfirmedOn = true;
  }
  if (_state == State::AwaitPowerOnAgain) {
    _action = GnssReadyAction::WaitReadyAgain;
    _state = State::AwaitReadyAgain;
  } else {
    _action = GnssReadyAction::WaitReady;
    _state = State::AwaitReady;
  }
}

void GnssReadyFlow::feedReadyWait(bool readySeen) {
  if (_state != State::AwaitReady && _state != State::AwaitReadyAgain) {
    return;
  }
  if (readySeen) {
    finish(GnssReadyResult::Ready, GnssReadyReason::ReadyUrc);
    return;
  }
  // The READY URC may have been missed (already consumed, or the engine was
  // already running): fall back to bounded readiness probes instead of assuming
  // failure. A missed URC is NOT a lost-sync condition.
  beginProbe();
}

void GnssReadyFlow::feedPowerOff(GnssCmdOutcome outcome) {
  if (_state != State::AwaitPowerOff) {
    return;
  }
  _recoveryUsed = true;  // the controlled power-cycle is consumed at most once
  if (outcome == GnssCmdOutcome::Accepted) {
    _action = GnssReadyAction::ConfirmPowerOff;
    _state = State::AwaitOffConfirm;
    return;
  }
  finish(GnssReadyResult::Unknown, GnssReadyReason::None);
}

void GnssReadyFlow::feedProbe(GnssProbeOutcome cgps, GnssProbeOutcome cgnss) {
  if (_state != State::Probing) {
    return;
  }
  ++_probeRounds;

  // A well-formed answer from EITHER command proves the AT QUERIES work -- it is
  // NOT proof that the GNSS engine is powered/booted. Readiness therefore ALSO
  // requires the verified power/boot evidence collected earlier in this flow (a
  // read-back ON, or an ACCEPTED power-on command). Without it an EMPTY (no-fix)
  // but well-formed answer must never be certified as "engine ready".
  const bool answered = (cgps == GnssProbeOutcome::Answered) ||
                        (cgnss == GnssProbeOutcome::Answered);
  if (answered && _powerConfirmedOn) {
    // Readiness of the ENGINE, not of the POSITION: an empty (no-fix) answer is
    // still readiness once the power/boot state was verified.
    finish(GnssReadyResult::Ready, GnssReadyReason::WellFormedFix);
    return;
  }
  if (answered) {
    // The queries answered, but the power/boot state was never confirmed: no
    // further probe round can verify it, so the caller gets an HONEST UNKNOWN
    // inside the existing bound. No extra power-cycle is added here; the caller
    // re-prepares the engine on its next bounded attempt.
    finish(GnssReadyResult::Unknown, GnssReadyReason::None);
    return;
  }

  const bool bothRejected = (cgps == GnssProbeOutcome::Rejected) &&
                            (cgnss == GnssProbeOutcome::Rejected);
  if (bothRejected) {
    // The exact real-hardware failure: state ON, yet BOTH position queries were
    // rejected. Apply ONE controlled power-cycle, but only if the engine reported
    // ON initially and no recovery has run yet.
    if (_plan.allowRecovery && !_recoveryUsed &&
        _initialState == GnssPowerState::On) {
      _action = GnssReadyAction::SendPowerOff;
      _state = State::AwaitPowerOff;
      return;
    }
    finish(GnssReadyResult::Unknown, GnssReadyReason::None);
    return;
  }

  // Mixed/inconclusive round: retry the probe, but only within the hard cap.
  if (_probeRounds < _plan.maxProbeRounds) {
    _action = GnssReadyAction::ProbeFixQueries;
    return;  // state stays Probing
  }
  finish(GnssReadyResult::Unknown, GnssReadyReason::None);
}

// ---------------------------------------------------------------------------
// Diagnostic summary text helpers
// ---------------------------------------------------------------------------

std::string gnssInitialPowerStateText(GnssPowerState state) {
  switch (state) {
    case GnssPowerState::On:
      return "initially ON";
    case GnssPowerState::Off:
      return "initially OFF";
    case GnssPowerState::Unknown:
      return "not understood / not reported";
  }
  return "not understood / not reported";
}

std::string gnssReadyReasonText(GnssReadyReason reason) {
  switch (reason) {
    case GnssReadyReason::ReadyUrc:
      return "confirmed by the +CGNSSPWR: READY! URC";
    case GnssReadyReason::WellFormedFix:
      return "confirmed by a well-formed fix answer";
    case GnssReadyReason::None:
      return "not confirmed within the bounded window";
  }
  return "not confirmed within the bounded window";
}

std::string gnssNmeaFixReason(bool anySentenceSeen, bool fixConfirmed) {
  if (fixConfirmed) {
    return "";  // a PASS prints no reason
  }
  if (anySentenceSeen) {
    return "sentences seen but no position fix";
  }
  // No sentence at all: the "sentences seen but no fix" wording would be a lie.
  return "NMEA not seen / fix not measured";
}

// ---------------------------------------------------------------------------
// Diagnostic summary resolution
// ---------------------------------------------------------------------------

CheckOutcome resolveCheckOutcome(bool measured,
                                 bool completed,
                                 bool desynchronised,
                                 CheckOutcome measuredOutcome) {
  if (!measured) {
    return CheckOutcome::Skip;  // the check never ran
  }
  if (!completed && desynchronised) {
    // The stage started but the channel was lost before it finished, so its
    // negative/unknown result is inconclusive -- NOT a SKIP (it WAS reached) and
    // NOT a FAIL that could have been caused by the desynchronisation.
    return CheckOutcome::Unknown;
  }
  return measuredOutcome;
}

}  // namespace parsers
