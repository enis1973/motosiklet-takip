#include "parsers.h"

#include <cstdlib>

namespace parsers {
namespace {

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

// Digits-only conversion; callers must validate with allDigits() first.
int toInt(const std::string& s) {
  int value = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    value = value * 10 + (s[i] - '0');
  }
  return value;
}

double parseDecimal(const std::string& s) {
  return std::atof(s.c_str());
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

// Parse a "ddmm.mmmm" / "dddmm.mmmm" field and validate the degree and minute
// ranges. `maxDegrees` is 90 for latitude and 180 for longitude.
bool parseDdmm(const std::string& field,
               int maxDegrees,
               double& outDegrees,
               std::string& reason) {
  if (field.empty()) {
    reason = "empty coordinate field";
    return false;
  }

  const size_t dot = field.find('.');
  const std::string intPart = (dot == std::string::npos) ? field : field.substr(0, dot);
  const std::string fracPart =
      (dot == std::string::npos) ? std::string() : field.substr(dot + 1);

  if (!allDigits(intPart)) {
    reason = "coordinate whole part is not numeric: '" + field + "'";
    return false;
  }
  if (!fracPart.empty() && !allDigits(fracPart)) {
    reason = "coordinate fractional part is not numeric: '" + field + "'";
    return false;
  }
  if (intPart.size() < 3 || intPart.size() > 5) {
    reason = "coordinate has an implausible digit count before the decimal point: '" +
             field + "'";
    return false;
  }

  const int packed = toInt(intPart);
  const int degrees = packed / 100;
  const int minutesWhole = packed % 100;

  double minutes = static_cast<double>(minutesWhole);
  if (!fracPart.empty()) {
    double scale = 1.0;
    for (size_t i = 0; i < fracPart.size(); ++i) {
      scale /= 10.0;
    }
    minutes += static_cast<double>(toInt(fracPart)) * scale;
  }

  if (degrees > maxDegrees || (degrees == maxDegrees && minutes > 0.0)) {
    reason = "degrees out of range in '" + field + "' (max " +
             std::to_string(maxDegrees) + ")";
    return false;
  }
  if (minutes < 0.0 || minutes >= 60.0) {
    reason = "minutes out of range in '" + field + "'";
    return false;
  }

  outDegrees = static_cast<double>(degrees) + minutes / 60.0;
  return true;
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

  if (!allDigits(fields[0])) {
    out.detail = "<n> is not numeric: '" + fields[0] + "'";
    return true;
  }
  out.n = toInt(fields[0]);

  if (!allDigits(fields[1])) {
    out.detail = "<stat> is not numeric: '" + fields[1] + "'";
    return true;
  }
  const int stat = toInt(fields[1]);
  if (stat < 0 || stat > 5) {
    out.stat = stat;
    out.state = RegState::UnknownValue;
    out.detail = "<stat> out of the documented 0..5 range";
    return true;
  }

  out.stat = stat;
  out.state = static_cast<RegState>(stat);
  out.parsed = true;

  if (fields.size() >= 3 && allDigits(fields[2])) {
    out.tac = toInt(fields[2]);
  }
  if (fields.size() >= 4 && allDigits(fields[3])) {
    out.ci = toInt(fields[3]);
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

  if (fields.empty() || !allDigits(fields[0])) {
    return true;  // present but not parseable -> caller shows UNKNOWN
  }
  out.rssi = toInt(fields[0]);
  out.parsed = true;

  if (fields.size() >= 2 && allDigits(fields[1])) {
    out.ber = toInt(fields[1]);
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
  if (!parseDdmm(latField, 90, latDegrees, reason)) {
    out.reason = reason;
    return GnssResult::Malformed;
  }
  if (!parseDdmm(lonField, 180, lonDegrees, reason)) {
    out.reason = reason;
    return GnssResult::Malformed;
  }

  out.latitude = (nsField[0] == 'S') ? -latDegrees : latDegrees;
  out.longitude = (ewField[0] == 'W') ? -lonDegrees : lonDegrees;
  out.ns = nsField[0];
  out.ew = ewField[0];

  if (fields.size() > 4) {
    out.utcDate = fields[4];
  }
  if (fields.size() > 5) {
    out.utcTime = fields[5];
  }
  if (fields.size() > 6 && !fields[6].empty()) {
    out.altitude = parseDecimal(fields[6]);
  }
  if (fields.size() > 7 && !fields[7].empty()) {
    out.speedKmh = parseDecimal(fields[7]);
  }
  if (fields.size() > 8 && !fields[8].empty()) {
    out.courseDeg = parseDecimal(fields[8]);
  }

  out.valid = true;
  return GnssResult::Ok;
}

}  // namespace parsers
