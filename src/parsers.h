#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Pure, hardware-free parsing of AT responses.
//
// Nothing in here depends on Arduino, so every rule below is exercised by the
// host tests in test/ (see `pio test -e native`). The rules encode the review
// findings:
//   * IMEI: only an exact 15-digit value (or the documented bare-line format)
//     is accepted, and IMEI-like digit runs are redacted from every log path.
//   * Registration: parsed FIELD BY FIELD with numeric validation; a query
//     that answered does not imply that the modem is registered.
//   * CSQ: 99 means "signal unknown" -- not "not attached".
//   * GNSS: +CGPSINFO fields are parsed and range-checked. The coordinate
//     formats are validated separately (ddmm.mmmmmm for latitude, dddmm.mmmmmm
//     for longitude): 1..6 fraction digits are accepted, the degree and minute
//     ranges are enforced (latitude 0..90, longitude 0..180, minutes 0..<60, and
//     zero minutes at the 90/180 boundary), and the fraction is parsed with a
//     fixed digit cap instead of an unbounded integer conversion. A rejected
//     coordinate NEVER echoes its own digits into the reason/log path.
//     Empty, missing or malformed data never yields a FIX.
//   * Numbers: an over-long or non-numeric field is REJECTED (reported as not
//     measured / UNKNOWN). It is never wrapped by integer overflow and is never
//     silently read as 0.
// ---------------------------------------------------------------------------

namespace parsers {

// ---------------------------------------------------------------------------
// Generic response helpers
// ---------------------------------------------------------------------------

// Copy the first line containing `token` (trimmed) into `outLine`.
// Returns false when the token is absent.
bool findLine(const std::string& response, const char* token, std::string& outLine);

// Copy EVERY line containing `token` (trimmed) into `outLines`, in order.
// Returns the number of matching lines (0 when the token is absent).
size_t findLines(const std::string& response,
                 const char* token,
                 std::vector<std::string>& outLines);

// Split `payload` on `sep`, keeping empty fields (field count is preserved).
std::vector<std::string> splitFields(const std::string& payload, char sep);

// Trim ASCII whitespace from both ends.
std::string trim(const std::string& s);

// ---------------------------------------------------------------------------
// IMEI
// ---------------------------------------------------------------------------

// True when `s` consists of exactly 15 ASCII digits.
bool isImeiDigits(const std::string& s);

// Extract the IMEI from an AT+CGSN response. Accepts the documented bare
// 15-digit line and (as a tolerated variant) the same value behind a
// "+CGSN:" token. Never returns a partial/short value.
bool extractImei(const std::string& response, std::string& outImei);

// Mask an identifier: keep the first 4 and the last 2 digits, '*' in between.
// Fewer than 7 digits collapses to "****".
std::string maskIdentifier(const std::string& value);

// Replace IMEI/IMEISV-like digit runs (14..17 digits) with a masked form.
// Applied to every raw modem line before it is printed.
std::string redactLongDigitRuns(const std::string& text);

// ---------------------------------------------------------------------------
// Network registration (AT+CREG? / AT+CGREG? / AT+CEREG?)
// ---------------------------------------------------------------------------

enum class RegState {
  NotPresent = -1,
  NotRegisteredNotSearching = 0,
  RegisteredHome = 1,
  Searching = 2,
  Denied = 3,
  UnknownValue = 4,
  RegisteredRoaming = 5,
};

struct Registration {
  bool present = false;  // the token line was found in the response
  bool parsed = false;   // the <stat> field was numeric and in range
  int n = -1;            // unsolicited-result flag (<n>), -1 when absent
  int stat = -1;         // <stat>, -1 when absent/invalid
  int tac = -1;          // EPS only, -1 when absent
  int ci = -1;           // EPS only, -1 when absent
  RegState state = RegState::NotPresent;
  std::string detail;

  // A real registration success (home or roaming) -- NOT merely a query success.
  bool registered() const {
    return parsed && (stat == 1 || stat == 5);
  }
};

// Parse the `<token>` line of a registration response, field by field, with
// numeric validation of `<n>` and `<stat>`.
//
// Returns false only when the token line is absent (the caller must then report
// UNKNOWN -- "not registered" is a different statement). When the line is
// present but unusable, `present` is true and `parsed` is false.
// Surrounding double quotes are stripped from sub-fields, because the EPS
// answer quotes its TAC/CI values (for example `"1234"`).
bool parseRegistration(const std::string& response,
                       const char* token,
                       Registration& out);

const char* regStateText(RegState state);

// ---------------------------------------------------------------------------
// Signal quality (AT+CSQ)
// ---------------------------------------------------------------------------

struct Signal {
  bool present = false;   // a "+CSQ:" line was found
  bool parsed = false;    // the RSSI field was numeric
  int rssi = -1;          // 0..31, or 99 = unknown
  int ber = -1;           // 0..7, or 99 = unknown
  bool unknown = false;   // rssi == 99 -> "signal unknown"
  int dbm = 0;            // valid only when parsed && !unknown

  bool known() const { return parsed && !unknown && rssi >= 0 && rssi <= 31; }
};

bool parseCsq(const std::string& response, Signal& out);

// ---------------------------------------------------------------------------
// GNSS power state (AT+CGNSSPWR?)
// ---------------------------------------------------------------------------
//
// Real modem answer example: "+CGNSSPWR: 1,0,1,0". The FIRST field is
// GNSS_Power_status: 0 = off, 1 = on. The later fields are OTHER sub-statuses
// and MUST NOT be read as the power state. The documented single-field answer
// and the extended 2..4-field answer are both accepted. A missing line, an
// empty/non-numeric first field, a first field other than 0/1, or an
// unsupported field count (> 4) is UNKNOWN.
enum class GnssPowerState { Unknown, Off, On };

GnssPowerState parseGnssPowerState(const std::string& response);

// ---------------------------------------------------------------------------
// GNSS (AT+CGPSINFO)
// ---------------------------------------------------------------------------
//
// Documented payload:
//   +CGPSINFO: <lat>,<N/S>,<long>,<E/W>,<date>,<utc>,<alt>,<speed>,<course>
// No-fix payload: "+CGPSINFO: ,,,,,,,," (all fields empty).
//
// Field units (verified against the official SIMCom documents):
//   <alt>    MSL altitude, metres -- may be negative (below sea level)
//   <speed>  speed over ground, KNOTS -- converted to km/h (x 1.852)
//   <course> course over ground, degrees
// Source: "A76XX Series GNSS Application Note" V1.03, section 5.2 (p.16-17) and
//         "A76XX Series AT Command Manual" V1.09, sections 24.2.11 / 24.2.12.
// The manual publishes NO numeric range for <course> ("Course. Degrees."), so
// no arbitrary range is invented here; only finiteness is required.
// ---------------------------------------------------------------------------

enum class GnssResult {
  Ok,        // valid fix with range-checked coordinates
  NoFix,     // well-formed but empty payload -> no fix yet
  Malformed, // non-empty payload that fails field/range validation
  Missing,   // no "+CGPSINFO:" line at all
};

// Documented <speed> unit is KNOTS, so the km/h figure is the raw value scaled
// by this factor: km/h = knots * 1.852.
constexpr double kKnotsToKmh = 1.852;

struct GnssFix {
  bool valid = false;
  double latitude = 0.0;
  double longitude = 0.0;
  char ns = 0;
  char ew = 0;
  std::string utcDate;
  std::string utcTime;

  // Optional measurements. A value is only meaningful when the matching
  // validity flag is true: an empty, malformed or out-of-range field leaves the
  // flag false and the value at its 0.0 default, so callers must print
  // "unknown" instead of a fabricated 0. A missing optional field never
  // invalidates an otherwise valid position.
  double altitude = 0.0;       // metres (MSL); may be negative
  bool altitudeValid = false;
  double speedKmh = 0.0;       // km/h, converted from the documented knots
  bool speedValid = false;     // false when absent/negative/unparseable
  double courseDeg = 0.0;      // degrees; no numeric range is documented
  bool courseValid = false;    // false when absent/unparseable/non-finite

  std::string reason;  // populated when the result is not Ok
};

GnssResult parseCgpsInfo(const std::string& response, GnssFix& out);

const char* gnssResultText(GnssResult result);

// ---------------------------------------------------------------------------
// GNSS (AT+CGNSSINFO)
// ---------------------------------------------------------------------------
//
// AT+CGNSSINFO (official A76XX AT Command Manual V1.09, §24.2.12) reports the
// fix MODE, the per-constellation satellite counts, the coordinate quartet, the
// UTC date/time, the speed/course AND the DOP figures (PDOP/HDOP/VDOP). Three
// official field orders exist and differ ONLY in how many constellation counts
// LEAD the coordinate quartet. The parser validates the <lat>,<N/S>,<long>,
// <E/W> quartet (checking BOTH the N/S and the E/W marker) and then selects the
// layout by that quartet's index (never by the raw field count):
//   * domestic        : <mode>,<GPS-SVs>,<BDO-SVs>,<quartet>,<date>,<time>,<alt>,<speed>,<course>,<PDOP>,<HDOP>,<VDOP>,<valid-SVs>
//   * standard        : <mode>,<GPS-SVs>,<GLO-SVs>,<BDO-SVs>,<quartet>,<date>,<time>,<alt>,<speed>,<course>,<PDOP>,<HDOP>,<VDOP>
//   * foreign/Galileo : <mode>,<GPS-SVs>,<BDO-SVs>,<GLO-SVs>,<GALILEO-SVs>,<quartet>,<date>,<time>,<alt>,<speed>,<course>,<PDOP>,<HDOP>,<VDOP>
// Quality fields are reported ONLY when the layout was recognised. The raw
// answer is never logged and NO coordinate is retained (only fix/quality).
// ---------------------------------------------------------------------------

struct CgnssInfo {
  bool present = false;   // a "+CGNSSINFO:" line was found
  bool allEmpty = false;  // well-formed but every field empty -> no fix yet
  bool fix = false;       // a valid, range-checked position quartet was found
  std::string reason;     // populated when `fix` is false

  // Coordinate-free DIAGNOSTICS. These describe ONLY the SHAPE of the answer
  // (field count / quartet position / where parsing stopped) -- never a raw line,
  // coordinate, date/time, URL or secret. `diag` is empty on success.
  int fieldCount = 0;     // comma-separated payload field count
  int quartetIndex = -1;  // index of the validated <lat>,<N/S>,<lon>,<E/W>
  std::string diag;       // short reason where parsing stopped (empty = ok)
  int candidateIndex = -1;  // marker-only candidate quartet start (-1 = none)
  std::string coordDiag;    // EXACT coordinate rule that failed (no values)

  // Position QUALITY (parsed only when the firmware-specific layout is known).
  // `countsParsed` records that the MODE and the leading constellation COUNTS
  // were recognised, INDEPENDENTLY of the DOP trio. It lets a caller tell a
  // "recognised layout with a missing DOP" apart from an "unrecognised layout" --
  // and it keeps the parsed mode/count available in BOTH cases. `qualityParsed`
  // additionally requires the DOP trio and is what the accept/reject gate uses;
  // this split therefore NEVER changes the gate decision.
  bool countsParsed = false;   // fix mode + satellite counts were recognised
  bool qualityParsed = false;  // ... AND the DOP trio was recognised
  int fixMode = -1;            // 0/1 no fix, 2 = 2D, 3 = 3D (documented)
  int satsUsed = -1;           // reported SV total (empty counts ignored)
  bool dopParsed = false;      // PDOP/HDOP/VDOP were recognised
  double pdop = 0.0;
  double hdop = 0.0;
  double vdop = 0.0;
  // PER-FIELD DOP status, packed: HIGH nibble = PDOP, LOW nibble = HDOP.
  //   0 = unknown, 1 = valid, 2 = empty, 3 = non-numeric, 4 = not > 0, 5 = > 50.
  // Filled ONLY when the layout and the counts were recognised (the same place the
  // DOP trio is read), so a rejection can say WHICH field failed and WHY. It is a
  // REPORTING field: the accept/reject decision and the thresholds are untouched.
  uint8_t dopStatus = 0;

  // --- OPT-IN position/time retention of THIS SAME answer -------------------
  // Filled ONLY when parseCgnssInfo() is called with keepFix == true, and ONLY
  // when THIS ONE answer produced BOTH a validated position quartet AND a
  // recognised quality layout. A position taken from one command can therefore
  // never be paired with the quality of a DIFFERENT command: either the caller
  // gets both from this measurement, or it gets neither. The default call
  // (keepFix == false) retains nothing, so the module's existing privacy rule is
  // unchanged. Nothing here is ever logged; a coordinate is copied out ONLY for
  // a caller that explicitly asked for it (the anchor estimator).
  bool coordinateValid = false;  // the quartet below belongs to THIS answer
  double latitude = 0.0;         // decimal degrees (both documented forms)
  double longitude = 0.0;        // decimal degrees
  int coordForm = 0;             // 0 none, 1 = ddmm.mmmmm, 2 = decimal degrees
  bool timePresent = false;      // <date> and <utc> were both reported
  std::string utcDate;           // ddmmyy, exactly as reported (NOT a position)
  std::string utcTime;           // hhmmss[.sss], exactly as reported

  // --- OPTIONAL METRIC fields of THIS SAME answer ---------------------------
  // Parsed alongside the position so a caller can pair the POSITION, the TIME,
  // the QUALITY, the SPEED and the COURSE of ONE measurement. A metric reported
  // by a DIFFERENT command is never substituted: an absent/empty/invalid field
  // leaves its flag FALSE and its value at 0 (nothing is fabricated).
  // <speed> is documented in the SAME unit as the +CGPSINFO <speed> field
  // (KNOTS: A76XX GNSS Application Note V1.03 section 5.2 / A76XX AT Command
  // Manual V1.09 section 24.2.11) and is converted to km/h identically.
  bool altitudeValid = false;    // <alt> (MSL metres; may be negative)
  double altitudeM = 0.0;
  bool speedValid = false;       // <speed> (documented KNOTS -> km/h)
  double speedKmh = 0.0;
  bool courseValid = false;      // <course> (degrees)
  double courseDeg = 0.0;
};

// `keepFix` (default false) asks the parser to also copy THIS answer's validated
// position and UTC fields out (see the fields above). The quality rules, the
// accepted coordinate forms and the diagnostics are IDENTICAL either way.
CgnssInfo parseCgnssInfo(const std::string& response, bool keepFix = false);

// Initial position-quality gate (manual §24.2.12). A fix is accepted only when
// the layout was recognised, the mode is at least `minFixMode` (3 = 3D), the
// satellite total is at least `minSats` and HDOP/PDOP are within bounds. On
// failure `reason` carries a SHORT, coordinate-free explanation.
bool cgnssQualityAccepted(const CgnssInfo& info, int minFixMode, int minSats,
                          double maxHdop, double maxPdop, std::string& reason);

// ---------------------------------------------------------------------------
// NMEA (streamed sentences: GGA / GSV / RMC)
// ---------------------------------------------------------------------------
//
// The sentence type is matched on its 3-letter name, so GP/GN/GL/GB/BD talkers
// are all accepted. Satellite counts and the fix flag use the same bounded
// numeric rules as the rest of this header. Coordinates are deliberately NOT
// retained: only the fix status and satellite counts are needed, so no position
// can leak into a log through this path.
// ---------------------------------------------------------------------------

struct NmeaSummary {
  bool sawGga = false;
  bool sawGsv = false;
  bool sawRmc = false;
  int sentenceCount = 0;  // recognised GGA/GSV/RMC sentences
  bool satellitesInViewValid = false;
  int satellitesInView = -1;  // UNIQUE constellation+PRN satellites seen in GSV
  bool satellitesUsedValid = false;
  int satellitesUsed = -1;    // <num sats used> from the GGA sentence
  bool fix = false;           // GGA quality > 0, or RMC status == 'A'

  // --- GGA quality (HDOP) ---------------------------------------------------
  // The GGA sentence carries <fixQuality>, <numSat> and <HDOP>. `fix` and
  // `satellitesUsed` above already hold quality/used; the HDOP is kept here as
  // its OWN value (never averaged) so it can be compared with a DIFFERENT
  // command's DOP. `ggaHasUtc` only records that a time-of-day was present; a
  // GGA time-of-day is NOT a full epoch and must never be treated as one.
  bool ggaHdopValid = false;
  double ggaHdop = 0.0;
  bool ggaHasUtc = false;

  // --- GSA (fix type + DOP), kept SEPARATE per talker/system ---------------
  // ONE GSA sentence reports the fix TYPE and PDOP/HDOP/VDOP for ONE satellite
  // system. Entries are NEVER merged or averaged: a repeat for the SAME talker
  // UPDATES that entry; a different talker is a different entry. NMEA 4.1 adds
  // an OPTIONAL system-ID as the LAST field after VDOP (1=GPS, 2=GLONASS,
  // 3=Galileo, 4=BeiDou, 5=QZSS, 6=NavIC); when it is absent `systemId` is -1
  // (it is NOT asserted to be 0). An empty/absent DOP leaves its flag FALSE.
  static constexpr size_t kMaxGsa = 8;
  struct GsaEntry {
    char talker[3];      // normalised 2-letter talker ("GP","GL","BD","GA","GN",...)
    int systemId;        // NMEA 4.1 system-ID (1..6), or -1 when not reported
    bool fixTypeValid;   // the fix-type field parsed (1/2/3)
    int fixType;         // 1 = no fix, 2 = 2D, 3 = 3D
    bool pdopValid; double pdop;
    bool hdopValid; double hdop;
    bool vdopValid; double vdop;
  };
  GsaEntry gsa[kMaxGsa] = {};
  int gsaCount = 0;         // DISTINCT per-talker GSA entries held
  bool sawGsa = false;      // at least one GSA sentence was seen
  int gsaSentenceCount = 0; // GSA sentences seen (may include repeats)
  int badChecksumCount = 0; // sentences rejected for a PRESENT but WRONG "*hh"

  // --- Satellite tracking from GSV (READ-ONLY; no coordinates are kept) -----
  // A GSV sentence is "<prn>,<elev>,<azim>,<snr>" repeated after the header.
  // <snr> is the C/N0 in dBHz (empty or 0 = no usable signal). EVERY satellite
  // with a valid PRN is an IN-VIEW satellite -- even when its C/N0 is empty/0,
  // exactly as the constellation "<sats in view>" header counts it.
  //
  // Satellites are tracked by UNIQUE identity (constellation + PRN) in ONE
  // fixed-size table, so the same satellite repeated across GSV cycles (and the
  // same PRN reused by a different constellation) is counted ONCE, and each
  // entry keeps the HIGHEST C/N0 seen for it. satellitesInView and EVERY
  // per-constellation count are DERIVED from this one table, so GPS(5) +
  // GLONASS(3) reports a TOTAL of 8 -- never the largest single constellation
  // header. satellitesWithSignal can therefore never exceed satellitesInView.
  // Storage is FIXED (no dynamic/unbounded record).
  bool hasSignalData = false;    // at least one UNIQUE satellite had C/N0 > 0
  int satellitesWithSignal = 0;  // UNIQUE satellites with C/N0 > 0 (<= in view)
  bool maxSnrValid = false;
  int maxSnr = -1;               // highest per-satellite C/N0 (dBHz)
  bool avgSnrValid = false;
  int avgSnr = -1;               // average of the per-satellite best C/N0 (dBHz)

  // Fixed, bounded table of UNIQUE in-view satellites (C/N0 may be 0).
  static constexpr size_t kMaxTrackedSats = 128;
  struct SatEntry {
    char constellation[3];  // normalised 2-letter key, e.g. "GP","GL","BD","GA"
    int prn;                // satellite id within the constellation
    int bestSnr;            // highest C/N0 (dBHz) seen; 0 = in view, no signal
  };
  SatEntry sats[kMaxTrackedSats] = {};
  int trackedSatCount = 0;  // number of UNIQUE in-view satellites (bounded)

  // Per-constellation UNIQUE satellites-in-view, DERIVED from the table above
  // (GP = GPS, GL = GLONASS, GB/BD = BeiDou, GA = Galileo). "Valid" means at
  // least one satellite of that constellation was tracked.
  bool gpsInViewValid = false;
  int gpsInView = -1;
  bool glonassInViewValid = false;
  int glonassInView = -1;
  bool beidouInViewValid = false;
  int beidouInView = -1;
  bool galileoInViewValid = false;
  int galileoInView = -1;
};

// Feed ONE line (typically "$GPGGA,...*hh"). Non-NMEA lines are ignored.
void parseNmeaLine(const std::string& line, NmeaSummary& summary);

// Convenience wrapper: split `text` into lines and summarise them.
NmeaSummary parseNmea(const std::string& text);

// ---------------------------------------------------------------------------
// Bounded GNSS fix-retry schedule (pure, hardware-free)
// ---------------------------------------------------------------------------
//
// After a bounded NMEA listen, the diagnostic re-queries AT+CGPSINFO and
// AT+CGNSSINFO at most `maxRounds` times, `intervalMs` apart, and never for
// longer than `budgetMs` in total. This helper decides whether another round is
// allowed and how long to wait, so the loop can neither run forever nor exceed
// its time budget. Keeping it pure makes those bounds host-testable.
struct FixRetryPlan {
  uint8_t maxRounds = 20;
  uint32_t intervalMs = 30000;  // 30 s
  uint32_t budgetMs = 600000;   // 10 min
};

// `completedRounds` = rounds already run. `elapsedMs` = time since the retry
// loop started. Returns true and sets `waitMs` when another round should run;
// false when the round cap OR the time budget is reached. `waitMs` is clipped
// so that elapsed + wait never exceeds `budgetMs`.
bool planFixRetry(const FixRetryPlan& plan,
                  uint8_t completedRounds,
                  uint32_t elapsedMs,
                  uint32_t& waitMs);

// ---------------------------------------------------------------------------
// Packet-data attach state (AT+CGATT?) -- READ-ONLY
// ---------------------------------------------------------------------------
//
// Documented answer: "+CGATT: 0" (detached) or "+CGATT: 1" (attached). Any other
// shape (missing line, empty/non-numeric field, value outside 0..1) is UNKNOWN:
// "we could not tell" is never turned into "detached".
enum class AttachState { Unknown, Detached, Attached };

AttachState parseCgatt(const std::string& response);

// ---------------------------------------------------------------------------
// PDP contexts (AT+CGDCONT?) -- READ-ONLY
// ---------------------------------------------------------------------------
//
// Documented answer, one line per context:
//   +CGDCONT: <cid>,"<PDP_type>","<APN>",<PDP_addr>,...
// The APN VALUE is NEVER retained or returned: the parser only reports whether a
// non-empty APN is defined (<apnPresent>) and keeps the (non-sensitive) PDP type
// and the context id, exactly as the read-only check requires.
struct PdpContext {
  int cid = -1;             // <cid>, -1 when absent/invalid
  std::string pdpType;      // e.g. "IP", "IPV4V6" (type only; not sensitive)
  bool apnPresent = false;  // a non-empty APN string was defined
  bool parsed = false;      // cid and PDP type were usable
};

struct PdpContexts {
  bool present = false;           // at least one "+CGDCONT:" line found
  std::vector<PdpContext> items;  // one entry per context line
  std::string detail;             // human-readable note on failure/partial data
};

bool parseCgdcont(const std::string& response, PdpContexts& out);

// ---------------------------------------------------------------------------
// PDP context activation (AT+CGACT?) -- READ-ONLY
// ---------------------------------------------------------------------------
//
// Documented answer, one line per context:
//   +CGACT: <cid>,<state>      (state: 0 = inactive, 1 = active)
struct PdpActivation {
  int cid = -1;
  int state = -1;  // 0 / 1, -1 when absent/invalid
  bool parsed = false;
};

struct PdpActivations {
  bool present = false;
  std::vector<PdpActivation> items;
  std::string detail;
};

bool parseCgact(const std::string& response, PdpActivations& out);

// ---------------------------------------------------------------------------
// Data context state (AT+CNACT?) -- optional build, READ-ONLY
// ---------------------------------------------------------------------------
//
// Supported by many SIMCom/A76XX builds:
//   +CNACT: <cid>,<state>[,<ip>]   (state: 0 = inactive, 1 = active)
// The IP field, when present, is NEVER retained: only the fact that a non-zero
// address was reported (<ipPresent>) is recorded, so the address cannot leak.
// A rejected/absent command is handled at the caller (ERROR -> UNKNOWN).
struct DataContext {
  int cid = -1;
  int state = -1;           // 0 / 1, -1 when absent/invalid
  bool stateParsed = false; // the <state> field was a valid 0/1
  bool ipPresent = false;   // a non-zero address was reported (value NOT retained)
  bool parsed = false;      // cid and state were usable
};

struct DataContexts {
  bool present = false;
  std::vector<DataContext> items;
  std::string detail;
};

bool parseCnact(const std::string& response, DataContexts& out);

// ---------------------------------------------------------------------------
// Privacy helpers for the packet-data checks
// ---------------------------------------------------------------------------

// Mask an APN VALUE: any non-empty APN becomes a FIXED, non-reversible token
// (neither the value nor its length is revealed); an empty APN stays empty.
// The real APN is never returned.
std::string maskApn(const std::string& apn);

// Mask an IP address: an empty value or the documented "no address" sentinel
// ("0.0.0.0" / "::") stays empty; any other address becomes a fixed token.
std::string maskIpAddress(const std::string& ip);

// Redact dotted-quad IPv4 addresses (four 1..3-digit octets, each <= 255) inside
// free text. Applied alongside the IMEI redaction so no log path can leak an
// assigned IP address. Non-IPv4 text (for example GNSS coordinates) is untouched.
std::string redactIpAddresses(const std::string& text);

// ---------------------------------------------------------------------------
// HTTP action URC (AT+HTTPACTION) -- READ-ONLY
// ---------------------------------------------------------------------------
//
// After AT+HTTPACTION=0 the modem later emits an unsolicited line:
//   +HTTPACTION: <method>,<statuscode>,<datalen>
//   method     : 0 = GET, 1 = POST, 2 = HEAD
//   statuscode : the HTTP status returned by the server, or 0 when the request
//                failed (for example a connection/DNS error) before any HTTP
//                status was received
//   datalen    : response body length in bytes (the body itself is not read by
//                the ESP32)
// A line that is present but unusable leaves `parsed` false; a missing line
// leaves `present` false (the caller then reports UNKNOWN / timeout).
struct HttpAction {
  bool present = false;
  bool parsed = false;
  int method = -1;    // -1 when absent/invalid
  int status = -1;    // 0 = request failed before any HTTP status
  int datalen = -1;   // response body length in bytes
  std::string detail;
};

bool parseHttpAction(const std::string& response, HttpAction& out);

// ---------------------------------------------------------------------------
// TLS / certificate READ-ONLY query parsers (A76XX AT manual, chapter 19)
// ---------------------------------------------------------------------------
//
// The A76XX HTTP(S) service selects a TLS context with
//   AT+HTTPPARA="SSLCFG",<sslcfg_id>          (default <sslcfg_id> = 0)
// and a context is configured with AT+CSSLCFG. Everything below only READS the
// current configuration; NOTHING here writes a context, a certificate or the
// clock, and no HTTPS request is made.
//
// Documented read forms (A76XX AT Command Manual V1.09):
//   AT+CSSLCFG=<ssl_ctx_index> -> +CSSLCFG:<idx>,<sslversion>,<authmode>,
//       <ignorelocaltime>,<negotiatetime>,<ca_file>,<clientcert_file>,
//       <clientkey_file>,<password_file>,<enableSNI_flag>
//   AT+CCLK?                   -> +CCLK:"yy/MM/dd,hh:mm:ss+zz"
//   AT+CCERTLIST               -> [+CCERTLIST:"<file_name>" ...]
//
// CORRECTION (important): <ca_file> is a certificate FILE NAME (.pem/.der,
// 5..108 CHARACTERS long), for example "ca.pem". It is NOT a numeric index; the
// "5..108" in the manual is the FILE NAME LENGTH range, not a value to pass.

// AT+CSSLCFG=<idx> -- the TLS context a "SSLCFG" id points at.
//   <sslversion>     : 0=SSL3.0, 1=TLS1.0, 2=TLS1.1, 3=TLS1.2, 4=All
//   <authmode>       : 0=none, 1=server (root CA needed), 2=server+client, 3=client
//   <ignorelocaltime>: 0=check the certificate against the modem clock, 1=ignore
//   <negotiatetime>  : 10..300 seconds
//   <enableSNI_flag> : 0=SNI off, 1=SNI on
struct CsslcfgContext {
  bool present = false;      // a "+CSSLCFG:" line was found
  bool parsed = false;       // the numeric core fields were usable
  int index = -1;            // <ssl_ctx_index>
  int sslversion = -1;       // -1 when absent/invalid
  int authmode = -1;         // -1 when absent/invalid
  int ignorelocaltime = -1;  // -1 when absent/invalid
  int negotiatetime = -1;    // seconds, -1 when absent/invalid
  std::string caFile;        // <ca_file> FILE NAME; empty = none assigned
  std::string clientCertFile;
  std::string clientKeyFile;
  std::string passwordFile;
  int enableSni = -1;        // -1 when absent/invalid
  std::string detail;

  // A CA file name is actually assigned to this context. This is the ONLY thing
  // that can enable server-certificate verification (together with authmode
  // 1..3); authmode 0 never verifies anything.
  bool caAssigned() const { return !caFile.empty(); }
};

bool parseCsslcfg(const std::string& response, CsslcfgContext& out);

// AT+CCLK? -- the modem real-time clock. `<time>` is "yy/MM/dd,hh:mm:ss+zz"
// (the sign before zz may be '+' or '-').
struct ModemClock {
  bool present = false;  // a "+CCLK:" line was found
  bool parsed = false;   // the payload matched the documented format
  std::string clock;     // the raw payload (surrounding quotes stripped)
  bool looksUnset = false;  // HEURISTIC: the documented power-on default
                            // (year 80 and 00:00:00) -- a hint, never a proof
  std::string detail;
};

bool parseCclk(const std::string& response, ModemClock& out);

// AT+CCERTLIST -- the certificate files stored on the module. When no
// certificate is stored the module answers with a bare "OK" and NO
// "+CCERTLIST:" line, so an empty list is NOT an error (the caller decides).
struct CertList {
  size_t lineCount = 0;            // "+CCERTLIST:" lines seen
  bool wellFormed = false;         // every line carried a non-empty file name
  std::vector<std::string> files;  // the file names, in order
  std::string detail;
};

bool parseCertList(const std::string& response, CertList& out);

// Human-readable text for the numeric TLS fields (reporting only).
const char* sslVersionText(int v);
const char* sslAuthModeText(int m);

// ---------------------------------------------------------------------------
// GNSS antenna / configuration READ-ONLY query parsers
// ---------------------------------------------------------------------------
//
// Single "<token>: <value>" query parsers for the antenna/signal stage. They
// never invent a value: a missing line leaves `present` false and an unusable
// value leaves `parsed` false (the caller then reports UNKNOWN). No write
// command (AT+CVAUXS=..., AT+CVAUXV=..., AT+CGNSSMODE=...) is ever sent.
// ---------------------------------------------------------------------------

// AT+CVAUXS? -- active-antenna auxiliary supply: "1" = on, "0" = off.
enum class SwitchState { Unknown, Off, On };
SwitchState parseSwitchValue(const std::string& response, const char* token);

// A single bounded numeric value (first comma field):
//   AT+CVAUXV?       -> millivolts
//   AT+CGNSSMODE?    -> constellation-mode value (reported as-is)
//   AT+CGPSNMEARATE? -> NMEA output rate (reported as-is)
struct UrcInt {
  bool present = false;  // the "<token>:" line was found
  bool parsed = false;   // the first field was a usable number
  int value = -1;        // -1 when absent/invalid (never a fabricated 0)
  std::string detail;
};
UrcInt parseUrcInt(const std::string& response, const char* token);

// A single text value (the payload after ":"):
//   AT+CGNSSNMEA? -> the active NMEA sentence list (reported as-is)
struct UrcText {
  bool present = false;
  std::string text;  // trimmed payload (surrounding quotes stripped)
  std::string detail;
};
UrcText parseUrcText(const std::string& response, const char* token);

// ---------------------------------------------------------------------------
// Bounded GNSS ready flow (pure, hardware-free)
// ---------------------------------------------------------------------------
//
// The A7670E GNSS engine MUST be confirmed READY before the diagnostic routes
// NMEA or runs the fix search. After AT+CGNSSPWR=1 the module emits the
// asynchronous URC "+CGNSSPWR: READY!"; a terminal OK on the power command only
// means "the command was ACCEPTED", NOT that the engine is ready. The observed
// real-hardware failure was exactly the gap between those two: the state read
// back ON and AT+CVAUXS/MODE/NMEA/RATE answered, yet BOTH AT+CGPSINFO and
// AT+CGNSSINFO kept returning terminal ERROR and no NMEA ever flowed.
//
// This class encodes the bounded sequence and its decisions so EVERY scenario is
// host-testable without a modem. The caller (diagnostics.cpp) drives it: it reads
// action(), performs the matching AT work, then reports the result through the
// relevant feed*() method, repeating until finished() becomes true.
//
// Safety properties encoded here:
//   * the power-on command is sent at most ONCE on the normal path;
//   * "command accepted" is recorded separately and is NEVER a readiness PASS;
//   * readiness is confirmed only by the READY URC, or by a well-formed fix answer
//     TOGETHER with the verified power/boot evidence (a read-back ON state, or an
//     ACCEPTED power-on command). A well-formed answer ALONE is never enough: it
//     proves the AT queries work, not that the engine is powered;
//   * the controlled recovery power-cycle runs at most ONCE, and only when the
//     engine reported ON yet BOTH position queries were rejected;
//   * every probe, OFF-confirmation and wait is capped, so the flow always ends.
// The caller still owns the REAL time bounds (config.h) and the desync latch.

enum class GnssReadyAction {
  QueryPowerState,   // send AT+CGNSSPWR? (read the current power state)
  SendPowerOn,       // send AT+CGNSSPWR=1 (once, on the normal path)
  WaitReady,         // bounded wait for the "+CGNSSPWR: READY!" URC
  ProbeFixQueries,   // bounded AT+CGPSINFO + AT+CGNSSINFO readiness probe
  SendPowerOff,      // recovery: AT+CGNSSPWR=0
  ConfirmPowerOff,   // recovery: AT+CGNSSPWR? until the state is OFF (bounded)
  SendPowerOnAgain,  // recovery: AT+CGNSSPWR=1
  WaitReadyAgain,    // recovery: bounded wait for the READY URC again
  Done,              // finished: the engine is confirmed READY
  GiveUp,            // finished: readiness could NOT be confirmed (UNKNOWN)
};

const char* gnssReadyActionText(GnssReadyAction action);

// Terminal outcome of an AT command, mirrored so the flow stays Arduino-free.
enum class GnssCmdOutcome {
  Accepted,     // terminal OK -> "command accepted" (NOT a readiness PASS)
  Rejected,     // terminal ERROR / +CME ERROR / +CMS ERROR
  NotAccepted,  // timeout / busy line / overflow / no usable answer
};

// Outcome of ONE readiness probe (AT+CGPSINFO + AT+CGNSSINFO).
enum class GnssProbeOutcome {
  Answered,      // terminal OK with a well-formed +CGPSINFO:/+CGNSSINFO: line
  Rejected,      // terminal ERROR
  Inconclusive,  // timeout / no line / not well-formed (we could not tell)
};

enum class GnssReadyResult { Ready, Unknown };
enum class GnssReadyReason { None, ReadyUrc, WellFormedFix };

struct GnssReadyPlan {
  uint32_t readyWaitMs = 15000;        // max wait for the READY URC
  uint32_t offConfirmWaitMs = 10000;   // max time to observe OFF after power-off
  uint32_t probeTimeoutMs = 5000;      // per probe command timeout
  uint8_t  maxProbeRounds = 3;         // hard cap on readiness probe rounds
  uint8_t  maxOffConfirmAttempts = 2;  // hard cap on OFF-confirm re-queries
  bool     allowRecovery = true;       // allow the single controlled power-cycle
};

class GnssReadyFlow {
 public:
  explicit GnssReadyFlow(const GnssReadyPlan& plan = GnssReadyPlan{});

  // The action the caller must perform next. Always a terminal action (Done or
  // GiveUp) once finished() is true.
  GnssReadyAction action() const { return _action; }
  bool finished() const { return _state == State::Finished; }

  GnssReadyResult result() const { return _result; }
  GnssReadyReason reason() const { return _reason; }

  GnssPowerState initialPowerState() const { return _initialState; }
  bool powerOnSent() const { return _powerOnSent; }
  bool powerOnAccepted() const { return _powerOnAccepted; }
  // The verified power/boot evidence this flow collected (read-back ON, or an
  // ACCEPTED power-on command). Readiness needs it IN ADDITION to a well-formed
  // answer -- the READY URC path does not.
  bool powerConfirmedOn() const { return _powerConfirmedOn; }
  bool readyUrcSeen() const { return _reason == GnssReadyReason::ReadyUrc; }
  bool readyViaWellFormed() const { return _reason == GnssReadyReason::WellFormedFix; }
  bool recoveryUsed() const { return _recoveryUsed; }
  uint8_t probeRounds() const { return _probeRounds; }
  uint8_t offConfirmAttempts() const { return _offConfirmAttempts; }
  const GnssReadyPlan& plan() const { return _plan; }

  // Result of QueryPowerState (initial) or ConfirmPowerOff (recovery).
  void feedPowerState(GnssPowerState state);
  // Result of SendPowerOn / SendPowerOnAgain.
  void feedPowerOn(GnssCmdOutcome outcome);
  // Result of WaitReady / WaitReadyAgain.
  void feedReadyWait(bool readySeen);
  // Result of SendPowerOff.
  void feedPowerOff(GnssCmdOutcome outcome);
  // Result of one ProbeFixQueries round.
  void feedProbe(GnssProbeOutcome cgps, GnssProbeOutcome cgnss);

 private:
  enum class State {
    AwaitInitialPower,
    AwaitPowerOn,
    AwaitReady,
    Probing,
    AwaitPowerOff,
    AwaitOffConfirm,
    AwaitPowerOnAgain,
    AwaitReadyAgain,
    Finished,
  };

  void finish(GnssReadyResult result, GnssReadyReason reason);
  void beginProbe();

  GnssReadyPlan _plan;
  State _state = State::AwaitInitialPower;
  GnssReadyAction _action = GnssReadyAction::QueryPowerState;
  GnssPowerState _initialState = GnssPowerState::Unknown;
  bool _powerOnSent = false;
  bool _powerOnAccepted = false;
  bool _powerConfirmedOn = false;  // read-back ON or ACCEPTED power-on
  bool _recoveryUsed = false;
  uint8_t _probeRounds = 0;
  uint8_t _offConfirmAttempts = 0;
  GnssReadyResult _result = GnssReadyResult::Unknown;
  GnssReadyReason _reason = GnssReadyReason::None;
};

// ---------------------------------------------------------------------------
// Diagnostic summary text helpers (pure, hardware-free)
// ---------------------------------------------------------------------------
//
// These keep the exact wording host-testable:
//   * gnssInitialPowerStateText() states "initially OFF"/"initially ON" plainly
//     and reserves "not understood" for a genuinely unreadable answer (so a
//     normal OFF start is never mislabelled);
//   * gnssNmeaFixReason() must NOT claim "sentences seen but no fix" when no NMEA
//     sentence was seen at all.
std::string gnssInitialPowerStateText(GnssPowerState state);
std::string gnssReadyReasonText(GnssReadyReason reason);
std::string gnssNmeaFixReason(bool anySentenceSeen, bool fixConfirmed);

// ---------------------------------------------------------------------------
// Diagnostic summary resolution (pure, hardware-free)
// ---------------------------------------------------------------------------
//
// The summary must NEVER downgrade an already-measured result to SKIP merely
// because a LATER command desynchronised the AT channel. This pure helper
// encodes that rule so it is exercised by the host tests:
//   * measured == false                  -> Skip   (the check never ran)
//   * measured but not completed while the
//     channel is desynchronised          -> Unknown(the check was cut short)
//   * otherwise                          -> the measured outcome
// A measured PASS is therefore always preserved, a check that was never reached
// is SKIP, and a stale answer can never become a PASS because the caller only
// records a PASS after it has been measured.
enum class CheckOutcome { Pass, Fail, Skip, Unknown };

CheckOutcome resolveCheckOutcome(bool measured,
                                 bool completed,
                                 bool desynchronised,
                                 CheckOutcome measuredOutcome);

}  // namespace parsers
