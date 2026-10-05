// ---------------------------------------------------------------------------
// Hardware-free tests for src/parsers.cpp.
//
// Run with:  pio test -e native
//
// These cover exactly the review findings for GNSS, network registration and
// IMEI masking: no board, no modem, no serial port is involved.
// ---------------------------------------------------------------------------

#include <unity.h>

#include <cmath>
#include <string>

#include "parsers.h"

namespace {

bool nearlyEqual(double a, double b, double tolerance) {
  return std::fabs(a - b) <= tolerance;
}

// Realistic +CGPSINFO answers (see the A76XX GNSS Application Note).
const char* kValidFixWithFix =
    "+CGPSINFO: 4055.2626,N,02919.8673,E,230715,120000.0,64.3,0.0,0.0\r\nOK\r\n";
const char* kNoFixEmptyFields = "+CGPSINFO: ,,,,,,,,\r\nOK\r\n";
const char* kNoFixEmptyPayload = "+CGPSINFO:\r\nOK\r\n";

}  // namespace

void setUp(void) {}
void tearDown(void) {}

// ===========================================================================
// GNSS -- valid data
// ===========================================================================
static void test_gnss_valid_fix_is_accepted_and_converted() {
  parsers::GnssFix fix;
  const parsers::GnssResult result = parsers::parseCgpsInfo(kValidFixWithFix, fix);

  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok, (int)result);
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_EQUAL_INT((int)'N', (int)fix.ns);
  TEST_ASSERT_EQUAL_INT((int)'E', (int)fix.ew);
  // 40 deg 55.2626' -> 40.921043..., 29 deg 19.8673' -> 29.331121...
  TEST_ASSERT_TRUE(nearlyEqual(fix.latitude, 40.9210433, 0.0005));
  TEST_ASSERT_TRUE(nearlyEqual(fix.longitude, 29.3311217, 0.0005));
  TEST_ASSERT_TRUE(nearlyEqual(fix.altitude, 64.3, 0.01));
  // The fixture carries alt 64.3 m, speed 0.0 knots and course 0.0 deg: all
  // three fields are PRESENT and valid. A real zero stays a valid zero (it is
  // not "unknown"), and the speed unit is knots -> km/h.
  TEST_ASSERT_TRUE(fix.altitudeValid);
  TEST_ASSERT_TRUE(fix.speedValid);
  TEST_ASSERT_TRUE(fix.courseValid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.speedKmh, 0.0, 1e-12));
}

static void test_gnss_south_west_signs_are_applied() {
  parsers::GnssFix fix;
  const std::string response = "+CGPSINFO: 3352.0000,S,15112.0000,W\r\nOK\r\n";
  const parsers::GnssResult result = parsers::parseCgpsInfo(response, fix);

  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok, (int)result);
  TEST_ASSERT_TRUE(fix.latitude < 0.0);
  TEST_ASSERT_TRUE(fix.longitude < 0.0);
  TEST_ASSERT_EQUAL_INT((int)'S', (int)fix.ns);
  TEST_ASSERT_EQUAL_INT((int)'W', (int)fix.ew);
}

static void test_gnss_leading_zeros_are_accepted() {
  parsers::GnssFix fix;
  const std::string response = "+CGPSINFO: 0555.5000,N,00555.5000,E\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(nearlyEqual(fix.latitude, 5.925, 0.0005));
  TEST_ASSERT_TRUE(nearlyEqual(fix.longitude, 5.925, 0.0005));
}

// ===========================================================================
// GNSS -- empty / missing data must NOT produce a fix
// ===========================================================================
static void test_gnss_empty_fields_is_no_fix() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::NoFix,
                        (int)parsers::parseCgpsInfo(kNoFixEmptyFields, fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_empty_payload_is_no_fix() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::NoFix,
                        (int)parsers::parseCgpsInfo(kNoFixEmptyPayload, fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_missing_line_is_missing() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Missing,
                        (int)parsers::parseCgpsInfo("OK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
  TEST_ASSERT_TRUE(fix.reason.size() > 0);
}

// ===========================================================================
// GNSS -- malformed data must NOT produce a fix
//
// This is the regression test for the old "any digit means FIX" heuristic:
// every one of these strings contains digits but none is a valid position.
// ===========================================================================
static void test_gnss_incomplete_fields_is_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Malformed,
                        (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.2626,N\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_latitude_degrees_out_of_range_is_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 9555.0000,N,02919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_longitude_degrees_out_of_range_is_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.0000,N,19019.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_minutes_out_of_range_is_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4065.0000,N,02919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_bad_direction_letters_are_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.2626,X,02919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.2626,N,02919.8673,Q\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_non_numeric_coordinates_are_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: abcd.0000,N,02919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.26a6,N,02919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_latitude_missing_while_others_present_is_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: ,N,02919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

// ===========================================================================
// GNSS -- digit-count / overflow safety (regression)
//
// The whole part must be EXACTLY 4 digits (latitude) or 5 (longitude) and the
// fraction is capped. A long digit run must be REJECTED -- never truncated,
// wrapped around or silently read as 0.
// ===========================================================================
static void test_gnss_over_long_whole_part_is_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo(
          "+CGPSINFO: 4055123456789012345678901234.0000,N,02919.8673,E\r\nOK\r\n",
          fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_over_long_fraction_is_malformed_and_not_read_as_zero() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo(
          "+CGPSINFO: 4055.123456789012345678901234567890,N,02919.8673,E\r\nOK\r\n",
          fix));
  TEST_ASSERT_FALSE(fix.valid);
  // The result stays invalid and the coordinate is not a wrapped/partial value.
  TEST_ASSERT_EQUAL_INT(0, (int)fix.latitude);
  TEST_ASSERT_TRUE(fix.reason.find("fraction") != std::string::npos);
}

static void test_gnss_missing_decimal_point_is_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055,N,02919,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_empty_fraction_after_dot_is_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.,N,02919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_latitude_needs_exactly_four_digits_before_the_dot() {
  parsers::GnssFix fix;
  // 3 digits and 5 digits are both wrong for a latitude.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 555.0000,N,02919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 40555.0000,N,02919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_longitude_needs_exactly_five_digits_before_the_dot() {
  parsers::GnssFix fix;
  // 4 digits and 6 digits are both wrong for a longitude.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.0000,N,2919.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.0000,N,029199.8673,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_degree_limits_with_zero_minutes_are_valid() {
  parsers::GnssFix fix;
  // Exactly 90 deg latitude and 180 deg longitude, both with zero minutes.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Ok,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 9000.0000,N,18000.0000,E\r\nOK\r\n", fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.latitude, 90.0, 1e-9));
  TEST_ASSERT_TRUE(nearlyEqual(fix.longitude, 180.0, 1e-9));
}

static void test_gnss_degree_limits_with_nonzero_minutes_are_malformed() {
  parsers::GnssFix fix;
  // 90 deg 0.0001' / 180 deg 0.0001' are out of range: at the limit the minutes
  // must be exactly zero.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 9000.0001,N,00000.0000,E\r\nOK\r\n", fix));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 0000.0000,N,18000.0001,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_minutes_just_below_sixty_are_valid() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Ok,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4059.9999,N,02959.9999,E\r\nOK\r\n", fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_TRUE(fix.latitude < 41.0);
  TEST_ASSERT_TRUE(nearlyEqual(fix.latitude, 41.0, 0.001));
  TEST_ASSERT_TRUE(fix.longitude < 30.0);
}

static void test_gnss_empty_longitude_with_latitude_present_is_malformed() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.2626,N,,E\r\nOK\r\n", fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_trailing_empty_optional_fields_are_tolerated() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Ok,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.2626,N,02919.8673,E,,,,\r\nOK\r\n",
                                  fix));
  TEST_ASSERT_TRUE(fix.valid);
}

static void test_gnss_over_long_optional_fields_are_not_trusted_or_wrapped() {
  parsers::GnssFix fix;
  // The position is valid, but the over-long altitude/speed and the "1e400"
  // course must not be wrapped or turned into inf: they stay INVALID (flag
  // false, value 0.0), never a fabricated 0 that looks measured.
  const std::string response =
      "+CGPSINFO: 4055.2626,N,02919.8673,E,230715,120000.0,"
      "123456789012345678901234567890.0,99999999999999999999.9,1e400\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_FALSE(fix.altitudeValid);
  TEST_ASSERT_FALSE(fix.speedValid);
  TEST_ASSERT_FALSE(fix.courseValid);
  TEST_ASSERT_EQUAL_INT(0, (int)fix.altitude);
  TEST_ASSERT_EQUAL_INT(0, (int)fix.speedKmh);
  TEST_ASSERT_EQUAL_INT(0, (int)fix.courseDeg);
  TEST_ASSERT_TRUE(std::isfinite(fix.altitude));
  TEST_ASSERT_TRUE(std::isfinite(fix.speedKmh));
  TEST_ASSERT_TRUE(std::isfinite(fix.courseDeg));
}

// ===========================================================================
// GNSS -- optional measurements: units and validity
//
// The documented <speed> unit is KNOTS (A76XX Series GNSS Application Note
// V1.03, section 5.2), so it is converted to km/h. Each optional measurement
// has its own validity flag: an absent/broken field is "unknown" (flag false),
// never a fabricated 0, and a missing optional field must not reject a valid
// position.
// ===========================================================================
static void test_gnss_speed_knots_are_converted_to_kmh() {
  parsers::GnssFix fix;
  // 10.0 knots * 1.852 = 18.52 km/h.
  const std::string response =
      "+CGPSINFO: 4055.2626,N,02919.8673,E,230715,120000.0,64.3,10.0,45.0\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_TRUE(fix.speedValid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.speedKmh, 10.0 * parsers::kKnotsToKmh, 1e-6));
  TEST_ASSERT_TRUE(nearlyEqual(fix.speedKmh, 18.52, 1e-6));
  TEST_ASSERT_TRUE(fix.altitudeValid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.altitude, 64.3, 0.01));
  TEST_ASSERT_TRUE(fix.courseValid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.courseDeg, 45.0, 1e-9));
}

static void test_gnss_valid_zero_speed_is_kept_as_a_real_zero() {
  parsers::GnssFix fix;
  // A stationary bike reports 0.0 knots: this is a real, valid measurement.
  const std::string response =
      "+CGPSINFO: 4055.2626,N,02919.8673,E,230715,120000.0,64.3,0.0,0.0\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.speedValid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.speedKmh, 0.0, 1e-12));
  TEST_ASSERT_TRUE(fix.courseValid);
}

static void test_gnss_missing_optional_measurements_are_unknown_not_zero() {
  parsers::GnssFix fix;
  // Only the position is present; the three optional fields are absent.
  const std::string response = "+CGPSINFO: 4055.2626,N,02919.8673,E\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_FALSE(fix.altitudeValid);
  TEST_ASSERT_FALSE(fix.speedValid);
  TEST_ASSERT_FALSE(fix.courseValid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.altitude, 0.0, 1e-12));
  TEST_ASSERT_TRUE(nearlyEqual(fix.speedKmh, 0.0, 1e-12));
  TEST_ASSERT_TRUE(nearlyEqual(fix.courseDeg, 0.0, 1e-12));
}

static void test_gnss_empty_optional_fields_are_unknown_not_zero() {
  parsers::GnssFix fix;
  const std::string response = "+CGPSINFO: 4055.2626,N,02919.8673,E,,,,\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_FALSE(fix.altitudeValid);
  TEST_ASSERT_FALSE(fix.speedValid);
  TEST_ASSERT_FALSE(fix.courseValid);
}

static void test_gnss_broken_optional_fields_do_not_reject_valid_position() {
  parsers::GnssFix fix;
  // Broken optional values (letters, exponent) must not turn a valid position
  // into MALFORMED and must not be read as 0.
  const std::string response =
      "+CGPSINFO: 4055.2626,N,02919.8673,E,230715,120000.0,abc,12x,1e3\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_FALSE(fix.altitudeValid);
  TEST_ASSERT_FALSE(fix.speedValid);
  TEST_ASSERT_FALSE(fix.courseValid);
}

static void test_gnss_negative_speed_is_rejected_but_position_survives() {
  parsers::GnssFix fix;
  const std::string response =
      "+CGPSINFO: 4055.2626,N,02919.8673,E,230715,120000.0,64.3,-5.0,45.0\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_FALSE(fix.speedValid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.speedKmh, 0.0, 1e-12));
  TEST_ASSERT_TRUE(fix.altitudeValid);  // sibling fields are unaffected
  TEST_ASSERT_TRUE(fix.courseValid);
}

static void test_gnss_negative_altitude_is_accepted() {
  parsers::GnssFix fix;
  const std::string response =
      "+CGPSINFO: 4055.2626,N,02919.8673,E,230715,120000.0,-12.5,0.0,0.0\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.altitudeValid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.altitude, -12.5, 1e-9));
}

static void test_gnss_high_speed_is_finite_after_the_unit_conversion() {
  parsers::GnssFix fix;
  const std::string response =
      "+CGPSINFO: 4055.2626,N,02919.8673,E,230715,120000.0,64.3,999999.9,0.0\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.speedValid);
  TEST_ASSERT_TRUE(std::isfinite(fix.speedKmh));
  TEST_ASSERT_TRUE(nearlyEqual(fix.speedKmh, 999999.9 * parsers::kKnotsToKmh, 1e-3));
}

static void test_gnss_course_accepts_any_finite_degrees_no_range_documented() {
  parsers::GnssFix fix;
  // The official manual only says "Course. Degrees." with NO numeric range, so
  // no arbitrary range is enforced: a finite value is accepted as-is.
  const std::string response =
      "+CGPSINFO: 4055.2626,N,02919.8673,E,230715,120000.0,64.3,0.0,359.9\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.courseValid);
  TEST_ASSERT_TRUE(nearlyEqual(fix.courseDeg, 359.9, 1e-9));
}

// ===========================================================================
// GNSS -- AT+CGNSSINFO (a DIFFERENT command from AT+CGPSINFO)
//
// The leading metadata fields vary between firmware builds, so the parser scans
// for a valid <lat>,<N/S>,<long>,<E/W> quartet instead of assuming indices.
// ===========================================================================
static void test_cgnssinfo_missing_line_is_reported_absent() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo("OK\r\n");
  TEST_ASSERT_FALSE(info.present);
  TEST_ASSERT_FALSE(info.fix);
  TEST_ASSERT_TRUE(info.reason.size() > 0);
}

static void test_cgnssinfo_all_empty_fields_is_no_fix() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo("+CGNSSINFO: ,,,,,,,,\r\nOK\r\n");
  TEST_ASSERT_TRUE(info.present);
  TEST_ASSERT_TRUE(info.allEmpty);
  TEST_ASSERT_FALSE(info.fix);
}

static void test_cgnssinfo_valid_quartet_behind_metadata_is_a_fix() {
  // mode/satellite counts are integers (no decimal point), so they can never be
  // mistaken for the "ddmm.mmmm" coordinate that follows.
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,8,4055.2626,N,02919.8673,E,230715,120000.0,64.3,0.0,0.0\r\nOK\r\n");
  TEST_ASSERT_TRUE(info.present);
  TEST_ASSERT_TRUE(info.fix);
}

static void test_cgnssinfo_non_empty_without_quartet_is_not_a_fix() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo("+CGNSSINFO: 3,8,123,45\r\nOK\r\n");
  TEST_ASSERT_TRUE(info.present);
  TEST_ASSERT_FALSE(info.fix);
  TEST_ASSERT_FALSE(info.allEmpty);
  TEST_ASSERT_TRUE(info.reason.size() > 0);
}

static void test_cgnssinfo_rejects_out_of_range_coordinate() {
  // 95 degrees is not a valid latitude: the quartet must be refused.
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,8,9555.0000,N,02919.8673,E\r\nOK\r\n");
  TEST_ASSERT_TRUE(info.present);
  TEST_ASSERT_FALSE(info.fix);
}

// ===========================================================================
// NMEA -- GGA / GSV / RMC summary
// ===========================================================================
static void test_nmea_gga_reports_fix_and_satellites_used() {
  parsers::NmeaSummary summary;
  parsers::parseNmeaLine(
      "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47", summary);
  TEST_ASSERT_TRUE(summary.sawGga);
  TEST_ASSERT_FALSE(summary.sawGsv);
  TEST_ASSERT_FALSE(summary.sawRmc);
  TEST_ASSERT_EQUAL_INT(1, summary.sentenceCount);
  TEST_ASSERT_TRUE(summary.fix);
  TEST_ASSERT_TRUE(summary.satellitesUsedValid);
  TEST_ASSERT_EQUAL_INT(8, summary.satellitesUsed);
}

static void test_nmea_gga_zero_quality_is_no_fix() {
  parsers::NmeaSummary summary;
  parsers::parseNmeaLine(
      "$GPGGA,123519,4807.038,N,01131.000,E,0,00,0.9,545.4,M,46.9,M,,*47", summary);
  TEST_ASSERT_TRUE(summary.sawGga);
  TEST_ASSERT_FALSE(summary.fix);
  TEST_ASSERT_TRUE(summary.satellitesUsedValid);
  TEST_ASSERT_EQUAL_INT(0, summary.satellitesUsed);
}

static void test_nmea_gsv_reports_satellites_in_view_using_the_maximum() {
  parsers::NmeaSummary summary;
  parsers::parseNmeaLine(
      "$GPGSV,3,1,11,03,03,111,00,04,15,270,00,06,01,010,00,13,06,292,00*74",
      summary);
  parsers::parseNmeaLine("$GPGSV,3,2,09,15,10,200,00*7C", summary);
  TEST_ASSERT_TRUE(summary.sawGsv);
  TEST_ASSERT_TRUE(summary.satellitesInViewValid);
  TEST_ASSERT_EQUAL_INT(11, summary.satellitesInView);
  TEST_ASSERT_FALSE(summary.fix);  // GSV alone is not a fix
}

static void test_nmea_rmc_active_is_fix_and_void_is_not() {
  parsers::NmeaSummary active;
  parsers::parseNmeaLine(
      "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A", active);
  TEST_ASSERT_TRUE(active.sawRmc);
  TEST_ASSERT_TRUE(active.fix);

  parsers::NmeaSummary voidFix;
  parsers::parseNmeaLine(
      "$GPRMC,123519,V,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A", voidFix);
  TEST_ASSERT_TRUE(voidFix.sawRmc);
  TEST_ASSERT_FALSE(voidFix.fix);
}

static void test_nmea_ignores_non_nmea_and_unknown_sentence_types() {
  parsers::NmeaSummary summary;
  parsers::parseNmeaLine("hello world", summary);
  parsers::parseNmeaLine("$GPGSA,A,3,04,05,,09,12,,,,,,,,1.8,1.0,1.5*33", summary);
  parsers::parseNmeaLine("+CGPSINFO: ,,,,,,,,", summary);
  TEST_ASSERT_EQUAL_INT(0, summary.sentenceCount);
  TEST_ASSERT_FALSE(summary.sawGga);
  TEST_ASSERT_FALSE(summary.sawGsv);
  TEST_ASSERT_FALSE(summary.sawRmc);
  TEST_ASSERT_FALSE(summary.fix);
}

static void test_nmea_over_long_satellite_field_is_not_wrapped() {
  parsers::NmeaSummary summary;
  parsers::parseNmeaLine("$GPGSV,1,1,99999999999999999999,x*00", summary);
  TEST_ASSERT_TRUE(summary.sawGsv);
  TEST_ASSERT_FALSE(summary.satellitesInViewValid);  // rejected, never wrapped
  TEST_ASSERT_EQUAL_INT(-1, summary.satellitesInView);
}

static void test_nmea_multiline_combines_gga_gsv_rmc() {
  const std::string block =
      "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47\r\n"
      "$GPGSV,3,1,11,03,03,111,00,04,15,270,00,06,01,010,00,13,06,292,00*74\r\n"
      "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A\r\n";
  const parsers::NmeaSummary summary = parsers::parseNmea(block);
  TEST_ASSERT_TRUE(summary.sawGga);
  TEST_ASSERT_TRUE(summary.sawGsv);
  TEST_ASSERT_TRUE(summary.sawRmc);
  TEST_ASSERT_EQUAL_INT(3, summary.sentenceCount);
  TEST_ASSERT_TRUE(summary.fix);
  TEST_ASSERT_TRUE(summary.satellitesInViewValid);
  TEST_ASSERT_EQUAL_INT(11, summary.satellitesInView);
  TEST_ASSERT_TRUE(summary.satellitesUsedValid);
  TEST_ASSERT_EQUAL_INT(8, summary.satellitesUsed);
}

// ===========================================================================
// Network registration
// ===========================================================================
static void test_registration_home_network_is_registered() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration("+CREG: 0,1\r\nOK\r\n", "+CREG:", reg));
  TEST_ASSERT_TRUE(reg.present);
  TEST_ASSERT_TRUE(reg.parsed);
  TEST_ASSERT_EQUAL_INT(0, reg.n);
  TEST_ASSERT_EQUAL_INT(1, reg.stat);
  TEST_ASSERT_EQUAL_INT((int)parsers::RegState::RegisteredHome, (int)reg.state);
  TEST_ASSERT_TRUE(reg.registered());
}

static void test_registration_roaming_counts_as_registered() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration("+CGREG: 0,5\r\nOK\r\n", "+CGREG:", reg));
  TEST_ASSERT_EQUAL_INT((int)parsers::RegState::RegisteredRoaming, (int)reg.state);
  TEST_ASSERT_TRUE(reg.registered());
}

static void test_registration_eps_fields_are_parsed_individually() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration(
      "+CEREG: 2,1,\"1234\",\"0AB12C3\"\r\nOK\r\n", "+CEREG:", reg));
  TEST_ASSERT_TRUE(reg.parsed);
  TEST_ASSERT_EQUAL_INT(2, reg.n);
  TEST_ASSERT_EQUAL_INT(1, reg.stat);
  TEST_ASSERT_EQUAL_INT(1234, reg.tac);
  TEST_ASSERT_TRUE(reg.registered());
}

static void test_registration_searching_is_not_registered() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration("+CREG: 0,2\r\nOK\r\n", "+CREG:", reg));
  TEST_ASSERT_TRUE(reg.parsed);
  TEST_ASSERT_EQUAL_INT((int)parsers::RegState::Searching, (int)reg.state);
  TEST_ASSERT_FALSE(reg.registered());
}

static void test_registration_denied_is_not_registered() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration("+CREG: 0,3\r\nOK\r\n", "+CREG:", reg));
  TEST_ASSERT_FALSE(reg.registered());
}

static void test_registration_non_numeric_status_is_not_parsed() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration("+CREG: 0,abc\r\nOK\r\n", "+CREG:", reg));
  TEST_ASSERT_TRUE(reg.present);
  TEST_ASSERT_FALSE(reg.parsed);
  TEST_ASSERT_FALSE(reg.registered());
  TEST_ASSERT_TRUE(reg.detail.size() > 0);
}

static void test_registration_out_of_range_status_is_not_parsed() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration("+CREG: 0,9\r\nOK\r\n", "+CREG:", reg));
  TEST_ASSERT_FALSE(reg.parsed);
  TEST_ASSERT_FALSE(reg.registered());
}

static void test_registration_missing_token_reports_absence() {
  parsers::Registration reg;
  TEST_ASSERT_FALSE(parsers::parseRegistration("OK\r\n", "+CREG:", reg));
  TEST_ASSERT_FALSE(reg.present);
  TEST_ASSERT_FALSE(reg.parsed);
  TEST_ASSERT_FALSE(reg.registered());
}

static void test_registration_single_field_is_rejected() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration("+CREG: 1\r\nOK\r\n", "+CREG:", reg));
  TEST_ASSERT_FALSE(reg.parsed);
  TEST_ASSERT_FALSE(reg.registered());
}

// Over-long numeric fields must be rejected, never wrapped into a plausible
// value and never reported as 0.
static void test_registration_over_long_n_is_rejected_and_not_read_as_zero() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration(
      "+CREG: 99999999999999999999,1\r\nOK\r\n", "+CREG:", reg));
  TEST_ASSERT_TRUE(reg.present);
  TEST_ASSERT_FALSE(reg.parsed);
  TEST_ASSERT_EQUAL_INT(-1, reg.n);  // rejected -> "absent", never 0/wrapped
  TEST_ASSERT_FALSE(reg.registered());
  TEST_ASSERT_TRUE(reg.detail.size() > 0);
}

static void test_registration_over_long_stat_is_rejected_and_not_read_as_zero() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration(
      "+CREG: 0,12345678901234567890\r\nOK\r\n", "+CREG:", reg));
  TEST_ASSERT_FALSE(reg.parsed);
  TEST_ASSERT_EQUAL_INT(-1, reg.stat);  // never wrapped into a plausible stat
  TEST_ASSERT_FALSE(reg.registered());
}

static void test_registration_over_long_tac_does_not_overflow() {
  parsers::Registration reg;
  TEST_ASSERT_TRUE(parsers::parseRegistration(
      "+CEREG: 2,1,\"12345678901234567890\",\"0AB12C3\"\r\nOK\r\n", "+CEREG:", reg));
  TEST_ASSERT_TRUE(reg.parsed);
  TEST_ASSERT_EQUAL_INT(1, reg.stat);
  TEST_ASSERT_TRUE(reg.registered());
  TEST_ASSERT_EQUAL_INT(-1, reg.tac);  // over-long -> rejected, not wrapped
  TEST_ASSERT_EQUAL_INT(-1, reg.ci);   // hex CI is not decimal -> not parsed
}

// ===========================================================================
// Signal quality (CSQ)
// ===========================================================================
static void test_csq_valid_rssi_maps_to_dbm() {
  parsers::Signal sig;
  TEST_ASSERT_TRUE(parsers::parseCsq("+CSQ: 22,0\r\nOK\r\n", sig));
  TEST_ASSERT_TRUE(sig.present);
  TEST_ASSERT_TRUE(sig.parsed);
  TEST_ASSERT_FALSE(sig.unknown);
  TEST_ASSERT_EQUAL_INT(22, sig.rssi);
  TEST_ASSERT_EQUAL_INT(-113 + 2 * 22, sig.dbm);
  TEST_ASSERT_TRUE(sig.known());
}

static void test_csq_99_means_unknown_not_disconnected() {
  parsers::Signal sig;
  TEST_ASSERT_TRUE(parsers::parseCsq("+CSQ: 99,99\r\nOK\r\n", sig));
  TEST_ASSERT_TRUE(sig.present);
  TEST_ASSERT_TRUE(sig.parsed);
  TEST_ASSERT_TRUE(sig.unknown);
  TEST_ASSERT_FALSE(sig.known());
}

static void test_csq_absent_is_not_present() {
  parsers::Signal sig;
  TEST_ASSERT_FALSE(parsers::parseCsq("OK\r\n", sig));
  TEST_ASSERT_FALSE(sig.present);
  TEST_ASSERT_FALSE(sig.known());
}

static void test_csq_non_numeric_is_not_parsed() {
  parsers::Signal sig;
  TEST_ASSERT_TRUE(parsers::parseCsq("+CSQ: ,0\r\nOK\r\n", sig));
  TEST_ASSERT_TRUE(sig.present);
  TEST_ASSERT_FALSE(sig.parsed);
  TEST_ASSERT_FALSE(sig.known());
}

static void test_csq_out_of_range_is_not_parsed() {
  parsers::Signal sig;
  TEST_ASSERT_TRUE(parsers::parseCsq("+CSQ: 40,0\r\nOK\r\n", sig));
  TEST_ASSERT_TRUE(sig.present);
  TEST_ASSERT_FALSE(sig.parsed);
  TEST_ASSERT_FALSE(sig.known());
}

static void test_csq_over_long_rssi_is_not_parsed() {
  parsers::Signal sig;
  TEST_ASSERT_TRUE(parsers::parseCsq("+CSQ: 99999999999999999999,0\r\nOK\r\n", sig));
  TEST_ASSERT_TRUE(sig.present);
  TEST_ASSERT_FALSE(sig.parsed);
  TEST_ASSERT_EQUAL_INT(-1, sig.rssi);  // rejected, never wrapped into 0..31
  TEST_ASSERT_FALSE(sig.known());
}

static void test_csq_over_long_ber_does_not_overflow() {
  parsers::Signal sig;
  TEST_ASSERT_TRUE(parsers::parseCsq("+CSQ: 22,99999999999999999999\r\nOK\r\n", sig));
  TEST_ASSERT_TRUE(sig.parsed);
  TEST_ASSERT_EQUAL_INT(22, sig.rssi);
  TEST_ASSERT_EQUAL_INT(-113 + 2 * 22, sig.dbm);
  TEST_ASSERT_EQUAL_INT(-1, sig.ber);  // rejected, not wrapped
}

// ===========================================================================
// IMEI extraction and masking
// ===========================================================================
static void test_imei_exact_15_digits_is_accepted() {
  std::string imei;
  TEST_ASSERT_TRUE(parsers::extractImei("123456789012345\r\nOK\r\n", imei));
  TEST_ASSERT_EQUAL_STRING("123456789012345", imei.c_str());
  TEST_ASSERT_TRUE(parsers::isImeiDigits(imei));
}

static void test_imei_short_or_long_values_are_rejected() {
  std::string imei;
  TEST_ASSERT_FALSE(parsers::extractImei("12345678901234\r\nOK\r\n", imei));   // 14
  TEST_ASSERT_FALSE(parsers::extractImei("1234567890123456\r\nOK\r\n", imei)); // 16
  TEST_ASSERT_TRUE(imei.empty());
}

static void test_imei_with_extra_text_is_rejected() {
  std::string imei;
  TEST_ASSERT_FALSE(parsers::extractImei("IMEI: 123456789012345\r\nOK\r\n", imei));
  TEST_ASSERT_TRUE(imei.empty());
}

static void test_imei_with_empty_response_is_rejected() {
  std::string imei;
  TEST_ASSERT_FALSE(parsers::extractImei("", imei));
  TEST_ASSERT_FALSE(parsers::extractImei("OK\r\n", imei));
}

static void test_imei_is_masked_to_first4_last2() {
  // "123456789012345" -> keep "1234" and the LAST two digits "45".
  TEST_ASSERT_EQUAL_STRING("1234*********45",
                           parsers::maskIdentifier("123456789012345").c_str());
}

static void test_mask_is_safe_for_short_values() {
  TEST_ASSERT_EQUAL_STRING("****", parsers::maskIdentifier("123").c_str());
  TEST_ASSERT_EQUAL_STRING("****", parsers::maskIdentifier("").c_str());
  TEST_ASSERT_EQUAL_STRING("****", parsers::maskIdentifier("123456").c_str());
}

// ===========================================================================
// IMEI redaction of raw log lines
// ===========================================================================
static void test_redaction_masks_a_15_digit_run_inside_raw_text() {
  const std::string line = "ATI: 123456789012345 firmware 1.2";
  TEST_ASSERT_EQUAL_STRING("ATI: 1234*********45 firmware 1.2",
                           parsers::redactLongDigitRuns(line).c_str());
}

static void test_redaction_masks_a_16_digit_imeisv_run() {
  const std::string line = "1234567890123456";
  TEST_ASSERT_EQUAL_STRING("1234**********56",
                           parsers::redactLongDigitRuns(line).c_str());
}

static void test_redaction_leaves_short_numbers_alone() {
  TEST_ASSERT_EQUAL_STRING("RSSI 22 / 31", parsers::redactLongDigitRuns("RSSI 22 / 31").c_str());
  // 13 digits: below the IMEI-like window (14..17) -> untouched.
  TEST_ASSERT_EQUAL_STRING("1234567890123",
                           parsers::redactLongDigitRuns("1234567890123").c_str());
}

static void test_redaction_masks_the_upper_bound_of_the_window() {
  // 17 digits sit inside the documented 14..17 safety window -> masked.
  TEST_ASSERT_EQUAL_STRING("1234***********67",
                           parsers::redactLongDigitRuns("12345678901234567").c_str());
}

// ===========================================================================
// Small shared helpers
// ===========================================================================
static void test_find_line_trims_and_matches() {
  std::string line;
  TEST_ASSERT_TRUE(parsers::findLine("  +CSQ: 22,0 \r\nOK\r\n", "+CSQ:", line));
  TEST_ASSERT_EQUAL_STRING("+CSQ: 22,0", line.c_str());
  TEST_ASSERT_FALSE(parsers::findLine("OK\r\n", "+CSQ:", line));
}

static void test_split_fields_keeps_empty_fields() {
  const std::vector<std::string> fields = parsers::splitFields("a,,c", ',');
  TEST_ASSERT_EQUAL_UINT32(3, (uint32_t)fields.size());
  TEST_ASSERT_EQUAL_STRING("", fields[1].c_str());
}

// ===========================================================================
// GNSS power state (AT+CGNSSPWR?) -- the FIRST field only
// ===========================================================================
static void test_cgnsspwr_single_field_one_is_on() {
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssPowerState::On,
      (int)parsers::parseGnssPowerState("+CGNSSPWR: 1\r\nOK\r\n"));
}

static void test_cgnsspwr_single_field_zero_is_off() {
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssPowerState::Off,
      (int)parsers::parseGnssPowerState("+CGNSSPWR: 0\r\nOK\r\n"));
}

static void test_cgnsspwr_extended_first_field_one_is_on() {
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssPowerState::On,
      (int)parsers::parseGnssPowerState("+CGNSSPWR: 1,0,1,0\r\nOK\r\n"));
}

static void test_cgnsspwr_extended_first_field_zero_is_off_ignores_later_fields() {
  // The later "1" fields are other sub-statuses and must NOT be read as the
  // power state: the FIRST field (0) wins.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssPowerState::Off,
      (int)parsers::parseGnssPowerState("+CGNSSPWR: 0,1,1,0\r\nOK\r\n"));
}

static void test_cgnsspwr_broken_responses_are_unknown() {
  // No power-state line at all.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssPowerState::Unknown,
      (int)parsers::parseGnssPowerState("OK\r\n"));
  // Non-numeric first field.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssPowerState::Unknown,
      (int)parsers::parseGnssPowerState("+CGNSSPWR: x,0,1,0\r\nOK\r\n"));
  // First field outside 0/1.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssPowerState::Unknown,
      (int)parsers::parseGnssPowerState("+CGNSSPWR: 2,0,1,0\r\nOK\r\n"));
  // Empty payload.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssPowerState::Unknown,
      (int)parsers::parseGnssPowerState("+CGNSSPWR: \r\nOK\r\n"));
  // Unsupported field count (> 4).
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssPowerState::Unknown,
      (int)parsers::parseGnssPowerState("+CGNSSPWR: 1,0,1,0,1\r\nOK\r\n"));
}

// ===========================================================================
// Bounded GNSS fix-search schedule (no infinite loop)
// ===========================================================================
static void test_fix_retry_plan_allows_rounds_up_to_the_cap() {
  parsers::FixRetryPlan plan;
  plan.maxRounds = 3;
  plan.intervalMs = 30000;
  plan.budgetMs = 600000;

  uint32_t wait = 0;
  // Rounds 1 and 2 are allowed a full interval before the next round.
  TEST_ASSERT_TRUE(parsers::planFixRetry(plan, 1, 0, wait));
  TEST_ASSERT_EQUAL_UINT32(30000, wait);
  TEST_ASSERT_TRUE(parsers::planFixRetry(plan, 2, 30000, wait));
  TEST_ASSERT_EQUAL_UINT32(30000, wait);
  // After the hard round cap, no further round is allowed.
  TEST_ASSERT_FALSE(parsers::planFixRetry(plan, 3, 60000, wait));
  TEST_ASSERT_EQUAL_UINT32(0, wait);
}

static void test_fix_retry_plan_clips_the_wait_and_stops_at_the_deadline() {
  parsers::FixRetryPlan plan;  // defaults: 20 rounds, 30 s, 10 min
  uint32_t wait = 0;

  // Only 5 s left of the 10-minute budget: the wait is clipped to 5 s.
  TEST_ASSERT_TRUE(parsers::planFixRetry(plan, 5, 595000, wait));
  TEST_ASSERT_EQUAL_UINT32(5000, wait);

  // At the deadline (and beyond) no further round may run -- no infinite loop.
  TEST_ASSERT_FALSE(parsers::planFixRetry(plan, 5, 600000, wait));
  TEST_ASSERT_EQUAL_UINT32(0, wait);
  TEST_ASSERT_FALSE(parsers::planFixRetry(plan, 5, 1200000, wait));
  TEST_ASSERT_EQUAL_UINT32(0, wait);

  // The round cap alone stops the loop even far from the deadline.
  TEST_ASSERT_FALSE(parsers::planFixRetry(plan, 20, 0, wait));
}

// ===========================================================================
// Packet data -- attach state (AT+CGATT?)
// ===========================================================================
static void test_cgatt_attached_is_attached() {
  TEST_ASSERT_EQUAL_INT((int)parsers::AttachState::Attached,
                        (int)parsers::parseCgatt("+CGATT: 1\r\nOK\r\n"));
}

static void test_cgatt_detached_is_detached() {
  TEST_ASSERT_EQUAL_INT((int)parsers::AttachState::Detached,
                        (int)parsers::parseCgatt("+CGATT: 0\r\nOK\r\n"));
}

static void test_cgatt_unknown_for_missing_or_bad_values() {
  // No attach-state line at all -> UNKNOWN (never "detached").
  TEST_ASSERT_EQUAL_INT((int)parsers::AttachState::Unknown,
                        (int)parsers::parseCgatt("OK\r\n"));
  // Empty first field.
  TEST_ASSERT_EQUAL_INT((int)parsers::AttachState::Unknown,
                        (int)parsers::parseCgatt("+CGATT: \r\nOK\r\n"));
  // Value outside 0..1.
  TEST_ASSERT_EQUAL_INT((int)parsers::AttachState::Unknown,
                        (int)parsers::parseCgatt("+CGATT: 2\r\nOK\r\n"));
  // Non-numeric.
  TEST_ASSERT_EQUAL_INT((int)parsers::AttachState::Unknown,
                        (int)parsers::parseCgatt("+CGATT: x\r\nOK\r\n"));
}

// ===========================================================================
// Packet data -- PDP contexts (AT+CGDCONT?)
//
// The APN VALUE must never be retained; only cid, PDP type and APN presence.
// ===========================================================================
static void test_cgdcont_single_context_is_parsed() {
  parsers::PdpContexts out;
  const std::string response =
      "+CGDCONT: 1,\"IP\",\"internet\",\"0.0.0.0\",0,0,0,0\r\nOK\r\n";
  TEST_ASSERT_TRUE(parsers::parseCgdcont(response, out));
  TEST_ASSERT_TRUE(out.present);
  TEST_ASSERT_EQUAL_INT(1, (int)out.items.size());
  TEST_ASSERT_EQUAL_INT(1, out.items[0].cid);
  TEST_ASSERT_EQUAL_STRING("IP", out.items[0].pdpType.c_str());
  TEST_ASSERT_TRUE(out.items[0].apnPresent);
  TEST_ASSERT_TRUE(out.items[0].parsed);
}

static void test_cgdcont_empty_apn_is_absent() {
  parsers::PdpContexts out;
  const std::string response =
      "+CGDCONT: 1,\"IP\",\"\",\"0.0.0.0\",0,0,0,0\r\nOK\r\n";
  TEST_ASSERT_TRUE(parsers::parseCgdcont(response, out));
  TEST_ASSERT_EQUAL_INT(1, (int)out.items.size());
  TEST_ASSERT_FALSE(out.items[0].apnPresent);
  TEST_ASSERT_EQUAL_STRING("IP", out.items[0].pdpType.c_str());
}

static void test_cgdcont_multiple_contexts_are_kept_apart() {
  parsers::PdpContexts out;
  const std::string response =
      "+CGDCONT: 1,\"IP\",\"internet\",\"0.0.0.0\",0,0,0,0\r\n"
      "+CGDCONT: 2,\"IPV4V6\",\"ims\",\"0.0.0.0\",0,0,0,0\r\n"
      "OK\r\n";
  TEST_ASSERT_TRUE(parsers::parseCgdcont(response, out));
  TEST_ASSERT_EQUAL_INT(2, (int)out.items.size());
  TEST_ASSERT_EQUAL_INT(1, out.items[0].cid);
  TEST_ASSERT_EQUAL_STRING("IP", out.items[0].pdpType.c_str());
  TEST_ASSERT_TRUE(out.items[0].apnPresent);
  TEST_ASSERT_EQUAL_INT(2, out.items[1].cid);
  TEST_ASSERT_EQUAL_STRING("IPV4V6", out.items[1].pdpType.c_str());
  TEST_ASSERT_TRUE(out.items[1].apnPresent);
}

static void test_cgdcont_missing_line_is_reported_absent() {
  parsers::PdpContexts out;
  TEST_ASSERT_FALSE(parsers::parseCgdcont("OK\r\n", out));
  TEST_ASSERT_FALSE(out.present);
  TEST_ASSERT_TRUE(out.detail.size() > 0);
}

static void test_cgdcont_bad_cid_is_not_parsed() {
  parsers::PdpContexts out;
  const std::string response =
      "+CGDCONT: abc,\"IP\",\"internet\",\"0.0.0.0\",0,0,0,0\r\nOK\r\n";
  TEST_ASSERT_TRUE(parsers::parseCgdcont(response, out));
  TEST_ASSERT_EQUAL_INT(1, (int)out.items.size());
  TEST_ASSERT_FALSE(out.items[0].parsed);
  TEST_ASSERT_EQUAL_INT(-1, out.items[0].cid);
}

static void test_cgdcont_over_long_cid_is_rejected_not_wrapped() {
  parsers::PdpContexts out;
  const std::string response =
      "+CGDCONT: 99999999999999999999,\"IP\",\"internet\",\"0.0.0.0\"\r\nOK\r\n";
  TEST_ASSERT_TRUE(parsers::parseCgdcont(response, out));
  TEST_ASSERT_EQUAL_INT(1, (int)out.items.size());
  TEST_ASSERT_FALSE(out.items[0].parsed);
  TEST_ASSERT_EQUAL_INT(-1, out.items[0].cid);  // rejected, never wrapped
}

// ===========================================================================
// Packet data -- context activation (AT+CGACT?)
// ===========================================================================
static void test_cgact_active_and_inactive_contexts() {
  parsers::PdpActivations out;
  const std::string response = "+CGACT: 1,1\r\n+CGACT: 2,0\r\nOK\r\n";
  TEST_ASSERT_TRUE(parsers::parseCgact(response, out));
  TEST_ASSERT_TRUE(out.present);
  TEST_ASSERT_EQUAL_INT(2, (int)out.items.size());
  TEST_ASSERT_TRUE(out.items[0].parsed);
  TEST_ASSERT_EQUAL_INT(1, out.items[0].cid);
  TEST_ASSERT_EQUAL_INT(1, out.items[0].state);
  TEST_ASSERT_TRUE(out.items[1].parsed);
  TEST_ASSERT_EQUAL_INT(0, out.items[1].state);
}

static void test_cgact_invalid_state_is_not_parsed() {
  parsers::PdpActivations out;
  TEST_ASSERT_TRUE(parsers::parseCgact("+CGACT: 1,2\r\nOK\r\n", out));
  TEST_ASSERT_EQUAL_INT(1, (int)out.items.size());
  TEST_ASSERT_FALSE(out.items[0].parsed);
  TEST_ASSERT_EQUAL_INT(1, out.items[0].cid);
}

static void test_cgact_missing_line_is_absent() {
  parsers::PdpActivations out;
  TEST_ASSERT_FALSE(parsers::parseCgact("OK\r\n", out));
  TEST_ASSERT_FALSE(out.present);
}

// ===========================================================================
// Packet data -- data context (AT+CNACT?, optional build)
// ===========================================================================
static void test_cnact_active_with_ip_keeps_presence_not_the_address() {
  parsers::DataContexts out;
  const std::string response = "+CNACT: 0,1,\"10.88.19.216\"\r\nOK\r\n";
  TEST_ASSERT_TRUE(parsers::parseCnact(response, out));
  TEST_ASSERT_TRUE(out.present);
  TEST_ASSERT_EQUAL_INT(1, (int)out.items.size());
  TEST_ASSERT_EQUAL_INT(0, out.items[0].cid);
  TEST_ASSERT_TRUE(out.items[0].stateParsed);
  TEST_ASSERT_EQUAL_INT(1, out.items[0].state);
  TEST_ASSERT_TRUE(out.items[0].ipPresent);
}

static void test_cnact_zero_address_is_not_a_present_ip() {
  parsers::DataContexts out;
  TEST_ASSERT_TRUE(parsers::parseCnact("+CNACT: 0,0,\"0.0.0.0\"\r\nOK\r\n", out));
  TEST_ASSERT_EQUAL_INT(1, (int)out.items.size());
  TEST_ASSERT_TRUE(out.items[0].stateParsed);
  TEST_ASSERT_EQUAL_INT(0, out.items[0].state);
  TEST_ASSERT_FALSE(out.items[0].ipPresent);
}

static void test_cnact_missing_line_reports_support_unknown() {
  parsers::DataContexts out;
  TEST_ASSERT_FALSE(parsers::parseCnact("OK\r\n", out));
  TEST_ASSERT_FALSE(out.present);
  TEST_ASSERT_TRUE(out.detail.size() > 0);
}

static void test_cnact_bad_state_is_not_parsed() {
  parsers::DataContexts out;
  TEST_ASSERT_TRUE(parsers::parseCnact("+CNACT: 0,x\r\nOK\r\n", out));
  TEST_ASSERT_EQUAL_INT(1, (int)out.items.size());
  TEST_ASSERT_FALSE(out.items[0].stateParsed);
}

// ===========================================================================
// Privacy -- APN/IP masking and IP redaction
// ===========================================================================
static void test_mask_apn_hides_value_and_length() {
  TEST_ASSERT_EQUAL_STRING("***", parsers::maskApn("internet").c_str());
  TEST_ASSERT_EQUAL_STRING(
      "***", parsers::maskApn("very.long.apn.example.carrier.net").c_str());
  TEST_ASSERT_EQUAL_STRING("", parsers::maskApn("").c_str());
}

static void test_mask_ip_hides_real_address_but_not_the_sentinels() {
  TEST_ASSERT_EQUAL_STRING("***", parsers::maskIpAddress("10.88.19.216").c_str());
  TEST_ASSERT_EQUAL_STRING("", parsers::maskIpAddress("0.0.0.0").c_str());
  TEST_ASSERT_EQUAL_STRING("", parsers::maskIpAddress("").c_str());
  TEST_ASSERT_EQUAL_STRING("", parsers::maskIpAddress("::").c_str());
}

static void test_redact_ip_addresses_masks_a_dotted_quad() {
  const std::string masked =
      parsers::redactIpAddresses("+CNACT: 0,1,\"10.88.19.216\"");
  TEST_ASSERT_EQUAL_STRING("+CNACT: 0,1,\"***.***.***.***\"", masked.c_str());
  TEST_ASSERT_TRUE(masked.find("10.88.19.216") == std::string::npos);
}

static void test_redact_ip_addresses_leaves_gnss_numbers_alone() {
  TEST_ASSERT_EQUAL_STRING(
      "+CGPSINFO: 4055.2626,N,02919.8673,E",
      parsers::redactIpAddresses("+CGPSINFO: 4055.2626,N,02919.8673,E").c_str());
}

static void test_redact_ip_addresses_rejects_out_of_range_octets() {
  // 256 and 999 are not valid octets -> not an IPv4 address, left untouched.
  TEST_ASSERT_EQUAL_STRING("256.1.1.1",
                           parsers::redactIpAddresses("256.1.1.1").c_str());
  TEST_ASSERT_EQUAL_STRING("999.1.1.1",
                           parsers::redactIpAddresses("999.1.1.1").c_str());
}

// ===========================================================================
// Generic helper -- findLines
// ===========================================================================
static void test_find_lines_returns_all_matching_lines() {
  std::vector<std::string> lines;
  const std::string response = "+CGACT: 1,1\r\n+CGACT: 2,0\r\nOK\r\n";
  TEST_ASSERT_EQUAL_UINT32(2,
                           (uint32_t)parsers::findLines(response, "+CGACT:", lines));
  TEST_ASSERT_EQUAL_STRING("+CGACT: 1,1", lines[0].c_str());
  TEST_ASSERT_EQUAL_STRING("+CGACT: 2,0", lines[1].c_str());
  TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)parsers::findLines("OK\r\n", "+CGACT:", lines));
}

// ===========================================================================
// HTTP action URC (AT+HTTPACTION)
//
// The URC carries method, HTTP status and response LENGTH only. A valid status
// (server answered) must be kept; status 0 means the request failed before any
// HTTP status. A missing line is "present == false" (caller -> UNKNOWN/timeout).
// ===========================================================================
static void test_httpaction_valid_status_is_parsed() {
  parsers::HttpAction a;
  TEST_ASSERT_TRUE(parsers::parseHttpAction("+HTTPACTION: 0,200,1256\r\n", a));
  TEST_ASSERT_TRUE(a.present);
  TEST_ASSERT_TRUE(a.parsed);
  TEST_ASSERT_EQUAL_INT(0, a.method);
  TEST_ASSERT_EQUAL_INT(200, a.status);
  TEST_ASSERT_EQUAL_INT(1256, a.datalen);
}

static void test_httpaction_error_status_is_kept() {
  parsers::HttpAction a;
  TEST_ASSERT_TRUE(parsers::parseHttpAction("+HTTPACTION: 0,404,0\r\n", a));
  TEST_ASSERT_TRUE(a.parsed);
  TEST_ASSERT_EQUAL_INT(404, a.status);
  TEST_ASSERT_EQUAL_INT(0, a.datalen);
}

static void test_httpaction_zero_status_means_no_http_response() {
  parsers::HttpAction a;
  TEST_ASSERT_TRUE(parsers::parseHttpAction("+HTTPACTION: 0,0,0\r\n", a));
  TEST_ASSERT_TRUE(a.parsed);
  TEST_ASSERT_EQUAL_INT(0, a.status);
}

static void test_httpaction_missing_line_is_absent() {
  parsers::HttpAction a;
  TEST_ASSERT_FALSE(parsers::parseHttpAction("OK\r\n", a));
  TEST_ASSERT_FALSE(a.present);
  TEST_ASSERT_TRUE(a.detail.size() > 0);
}

static void test_httpaction_incomplete_is_present_but_not_parsed() {
  parsers::HttpAction a;
  TEST_ASSERT_TRUE(parsers::parseHttpAction("+HTTPACTION: 0,200\r\n", a));
  TEST_ASSERT_TRUE(a.present);
  TEST_ASSERT_FALSE(a.parsed);
}

static void test_httpaction_non_numeric_is_not_parsed() {
  parsers::HttpAction a;
  TEST_ASSERT_TRUE(parsers::parseHttpAction("+HTTPACTION: x,200,10\r\n", a));
  TEST_ASSERT_TRUE(a.present);
  TEST_ASSERT_FALSE(a.parsed);
  TEST_ASSERT_EQUAL_INT(-1, a.method);  // rejected -> absent, never 0
}

static void test_httpaction_over_long_datalen_is_rejected_not_wrapped() {
  parsers::HttpAction a;
  TEST_ASSERT_TRUE(parsers::parseHttpAction(
      "+HTTPACTION: 0,200,99999999999999999999\r\n", a));
  TEST_ASSERT_TRUE(a.present);
  TEST_ASSERT_FALSE(a.parsed);
  TEST_ASSERT_EQUAL_INT(-1, a.datalen);  // rejected, never wrapped
}

int main(int, char**) {
  UNITY_BEGIN();

  RUN_TEST(test_gnss_valid_fix_is_accepted_and_converted);
  RUN_TEST(test_gnss_south_west_signs_are_applied);
  RUN_TEST(test_gnss_leading_zeros_are_accepted);
  RUN_TEST(test_gnss_empty_fields_is_no_fix);
  RUN_TEST(test_gnss_empty_payload_is_no_fix);
  RUN_TEST(test_gnss_missing_line_is_missing);
  RUN_TEST(test_gnss_incomplete_fields_is_malformed);
  RUN_TEST(test_gnss_latitude_degrees_out_of_range_is_malformed);
  RUN_TEST(test_gnss_longitude_degrees_out_of_range_is_malformed);
  RUN_TEST(test_gnss_minutes_out_of_range_is_malformed);
  RUN_TEST(test_gnss_bad_direction_letters_are_malformed);
  RUN_TEST(test_gnss_non_numeric_coordinates_are_malformed);
  RUN_TEST(test_gnss_latitude_missing_while_others_present_is_malformed);
  RUN_TEST(test_gnss_over_long_whole_part_is_malformed);
  RUN_TEST(test_gnss_over_long_fraction_is_malformed_and_not_read_as_zero);
  RUN_TEST(test_gnss_missing_decimal_point_is_malformed);
  RUN_TEST(test_gnss_empty_fraction_after_dot_is_malformed);
  RUN_TEST(test_gnss_latitude_needs_exactly_four_digits_before_the_dot);
  RUN_TEST(test_gnss_longitude_needs_exactly_five_digits_before_the_dot);
  RUN_TEST(test_gnss_degree_limits_with_zero_minutes_are_valid);
  RUN_TEST(test_gnss_degree_limits_with_nonzero_minutes_are_malformed);
  RUN_TEST(test_gnss_minutes_just_below_sixty_are_valid);
  RUN_TEST(test_gnss_empty_longitude_with_latitude_present_is_malformed);
  RUN_TEST(test_gnss_trailing_empty_optional_fields_are_tolerated);
  RUN_TEST(test_gnss_over_long_optional_fields_are_not_trusted_or_wrapped);
  RUN_TEST(test_gnss_speed_knots_are_converted_to_kmh);
  RUN_TEST(test_gnss_valid_zero_speed_is_kept_as_a_real_zero);
  RUN_TEST(test_gnss_missing_optional_measurements_are_unknown_not_zero);
  RUN_TEST(test_gnss_empty_optional_fields_are_unknown_not_zero);
  RUN_TEST(test_gnss_broken_optional_fields_do_not_reject_valid_position);
  RUN_TEST(test_gnss_negative_speed_is_rejected_but_position_survives);
  RUN_TEST(test_gnss_negative_altitude_is_accepted);
  RUN_TEST(test_gnss_high_speed_is_finite_after_the_unit_conversion);
  RUN_TEST(test_gnss_course_accepts_any_finite_degrees_no_range_documented);

  RUN_TEST(test_cgnssinfo_missing_line_is_reported_absent);
  RUN_TEST(test_cgnssinfo_all_empty_fields_is_no_fix);
  RUN_TEST(test_cgnssinfo_valid_quartet_behind_metadata_is_a_fix);
  RUN_TEST(test_cgnssinfo_non_empty_without_quartet_is_not_a_fix);
  RUN_TEST(test_cgnssinfo_rejects_out_of_range_coordinate);

  RUN_TEST(test_nmea_gga_reports_fix_and_satellites_used);
  RUN_TEST(test_nmea_gga_zero_quality_is_no_fix);
  RUN_TEST(test_nmea_gsv_reports_satellites_in_view_using_the_maximum);
  RUN_TEST(test_nmea_rmc_active_is_fix_and_void_is_not);
  RUN_TEST(test_nmea_ignores_non_nmea_and_unknown_sentence_types);
  RUN_TEST(test_nmea_over_long_satellite_field_is_not_wrapped);
  RUN_TEST(test_nmea_multiline_combines_gga_gsv_rmc);

  RUN_TEST(test_registration_home_network_is_registered);
  RUN_TEST(test_registration_roaming_counts_as_registered);
  RUN_TEST(test_registration_eps_fields_are_parsed_individually);
  RUN_TEST(test_registration_searching_is_not_registered);
  RUN_TEST(test_registration_denied_is_not_registered);
  RUN_TEST(test_registration_non_numeric_status_is_not_parsed);
  RUN_TEST(test_registration_out_of_range_status_is_not_parsed);
  RUN_TEST(test_registration_missing_token_reports_absence);
  RUN_TEST(test_registration_single_field_is_rejected);
  RUN_TEST(test_registration_over_long_n_is_rejected_and_not_read_as_zero);
  RUN_TEST(test_registration_over_long_stat_is_rejected_and_not_read_as_zero);
  RUN_TEST(test_registration_over_long_tac_does_not_overflow);

  RUN_TEST(test_csq_valid_rssi_maps_to_dbm);
  RUN_TEST(test_csq_99_means_unknown_not_disconnected);
  RUN_TEST(test_csq_absent_is_not_present);
  RUN_TEST(test_csq_non_numeric_is_not_parsed);
  RUN_TEST(test_csq_out_of_range_is_not_parsed);
  RUN_TEST(test_csq_over_long_rssi_is_not_parsed);
  RUN_TEST(test_csq_over_long_ber_does_not_overflow);

  RUN_TEST(test_imei_exact_15_digits_is_accepted);
  RUN_TEST(test_imei_short_or_long_values_are_rejected);
  RUN_TEST(test_imei_with_extra_text_is_rejected);
  RUN_TEST(test_imei_with_empty_response_is_rejected);
  RUN_TEST(test_imei_is_masked_to_first4_last2);
  RUN_TEST(test_mask_is_safe_for_short_values);

  RUN_TEST(test_redaction_masks_a_15_digit_run_inside_raw_text);
  RUN_TEST(test_redaction_masks_a_16_digit_imeisv_run);
  RUN_TEST(test_redaction_leaves_short_numbers_alone);
  RUN_TEST(test_redaction_masks_the_upper_bound_of_the_window);

  RUN_TEST(test_find_line_trims_and_matches);
  RUN_TEST(test_split_fields_keeps_empty_fields);

  RUN_TEST(test_fix_retry_plan_allows_rounds_up_to_the_cap);
  RUN_TEST(test_fix_retry_plan_clips_the_wait_and_stops_at_the_deadline);

  RUN_TEST(test_cgnsspwr_single_field_one_is_on);
  RUN_TEST(test_cgnsspwr_single_field_zero_is_off);
  RUN_TEST(test_cgnsspwr_extended_first_field_one_is_on);
  RUN_TEST(test_cgnsspwr_extended_first_field_zero_is_off_ignores_later_fields);
  RUN_TEST(test_cgnsspwr_broken_responses_are_unknown);

  RUN_TEST(test_cgatt_attached_is_attached);
  RUN_TEST(test_cgatt_detached_is_detached);
  RUN_TEST(test_cgatt_unknown_for_missing_or_bad_values);

  RUN_TEST(test_cgdcont_single_context_is_parsed);
  RUN_TEST(test_cgdcont_empty_apn_is_absent);
  RUN_TEST(test_cgdcont_multiple_contexts_are_kept_apart);
  RUN_TEST(test_cgdcont_missing_line_is_reported_absent);
  RUN_TEST(test_cgdcont_bad_cid_is_not_parsed);
  RUN_TEST(test_cgdcont_over_long_cid_is_rejected_not_wrapped);

  RUN_TEST(test_cgact_active_and_inactive_contexts);
  RUN_TEST(test_cgact_invalid_state_is_not_parsed);
  RUN_TEST(test_cgact_missing_line_is_absent);

  RUN_TEST(test_cnact_active_with_ip_keeps_presence_not_the_address);
  RUN_TEST(test_cnact_zero_address_is_not_a_present_ip);
  RUN_TEST(test_cnact_missing_line_reports_support_unknown);
  RUN_TEST(test_cnact_bad_state_is_not_parsed);

  RUN_TEST(test_mask_apn_hides_value_and_length);
  RUN_TEST(test_mask_ip_hides_real_address_but_not_the_sentinels);
  RUN_TEST(test_redact_ip_addresses_masks_a_dotted_quad);
  RUN_TEST(test_redact_ip_addresses_leaves_gnss_numbers_alone);
  RUN_TEST(test_redact_ip_addresses_rejects_out_of_range_octets);

  RUN_TEST(test_find_lines_returns_all_matching_lines);

  RUN_TEST(test_httpaction_valid_status_is_parsed);
  RUN_TEST(test_httpaction_error_status_is_kept);
  RUN_TEST(test_httpaction_zero_status_means_no_http_response);
  RUN_TEST(test_httpaction_missing_line_is_absent);
  RUN_TEST(test_httpaction_incomplete_is_present_but_not_parsed);
  RUN_TEST(test_httpaction_non_numeric_is_not_parsed);
  RUN_TEST(test_httpaction_over_long_datalen_is_rejected_not_wrapped);

  return UNITY_END();
}
