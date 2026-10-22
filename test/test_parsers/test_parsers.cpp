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
  // The reason is generic and must NOT echo the rejected coordinate.
  TEST_ASSERT_TRUE(fix.reason.size() > 0);
  TEST_ASSERT_TRUE(fix.reason.find("1234567890") == std::string::npos);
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

// ===========================================================================
// GNSS -- coordinate precision 1..6 (A76XX ddmm.mmmmmm / dddmm.mmmmmm)
//
// The GNSS Application Note documents up to SIX fractional digits, so a real
// 5- or 6-digit fix (for example 3826.28853) MUST be accepted. Seven digits,
// minutes >= 60, degrees past 90/180 and a non-zero minute AT the 90/180 limit
// are all rejected -- and the rejection reason NEVER echoes the coordinate.
// ===========================================================================
static void test_gnss_latitude_five_and_six_digit_fractions_are_valid() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Ok,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 3826.28853,N,02919.8673,E\r\nOK\r\n",
                                  fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Ok,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 3826.288531,N,02919.8673,E\r\nOK\r\n",
                                  fix));
  TEST_ASSERT_TRUE(fix.valid);
}

static void test_gnss_longitude_five_and_six_digit_fractions_are_valid() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Ok,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.2626,N,02919.86735,E\r\nOK\r\n",
                                  fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Ok,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.2626,N,02919.867351,E\r\nOK\r\n",
                                  fix));
  TEST_ASSERT_TRUE(fix.valid);
}

static void test_gnss_seven_digit_fraction_is_rejected() {
  parsers::GnssFix fix;
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.2626512,N,02919.8673,E\r\nOK\r\n",
                                  fix));
  TEST_ASSERT_FALSE(fix.valid);
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 4055.2626,N,02919.8673123,E\r\nOK\r\n",
                                  fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_six_digit_boundary_minutes_must_still_be_zero() {
  parsers::GnssFix fix;
  // 90 deg 0.000000' / 180 deg 0.000000' are fine; the smallest non-zero minute
  // at the boundary (0.000001') is still out of range.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Ok,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 9000.000000,N,18000.000000,E\r\nOK\r\n",
                                  fix));
  TEST_ASSERT_TRUE(fix.valid);
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::GnssResult::Malformed,
      (int)parsers::parseCgpsInfo("+CGPSINFO: 9000.000001,N,00000.000000,E\r\nOK\r\n",
                                  fix));
  TEST_ASSERT_FALSE(fix.valid);
}

static void test_gnss_valid_fix_does_not_leak_the_coordinate() {
  parsers::GnssFix fix;
  const std::string response = "+CGPSINFO: 3826.28853,N,02919.86731,E\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Ok,
                        (int)parsers::parseCgpsInfo(response, fix));
  TEST_ASSERT_TRUE(fix.valid);
  // A successful parse prints no reason at all...
  TEST_ASSERT_TRUE(fix.reason.empty());
  // ...and no coordinate fragment may appear anywhere.
  TEST_ASSERT_TRUE(fix.reason.find("3826") == std::string::npos);
  TEST_ASSERT_TRUE(fix.reason.find("28853") == std::string::npos);
}

static void test_gnss_rejection_reason_never_contains_the_coordinate() {
  parsers::GnssFix fix;
  // Precision invalid (7 fraction digits): the reason must be generic.
  const std::string precision = "+CGPSINFO: 4055.2626512,N,02919.8673,E\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Malformed,
                        (int)parsers::parseCgpsInfo(precision, fix));
  TEST_ASSERT_FALSE(fix.valid);
  TEST_ASSERT_TRUE(fix.reason.size() > 0);
  TEST_ASSERT_TRUE(fix.reason.find("4055") == std::string::npos);
  TEST_ASSERT_TRUE(fix.reason.find("2626512") == std::string::npos);
  TEST_ASSERT_TRUE(fix.reason.find("4055.2626512") == std::string::npos);

  // Range invalid (95 deg): the reason must be generic too.
  const std::string range = "+CGPSINFO: 9555.12345,N,02919.8673,E\r\nOK\r\n";
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssResult::Malformed,
                        (int)parsers::parseCgpsInfo(range, fix));
  TEST_ASSERT_TRUE(fix.reason.find("9555") == std::string::npos);
  TEST_ASSERT_TRUE(fix.reason.find("12345") == std::string::npos);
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
// ===========================================================================
// AT+CGNSSINFO opt-in POSITION/TIME retention. A caller that explicitly asks for
// the fix receives the position AND the quality AND the UTC of the SAME answer --
// never a position from one command paired with the quality of another. The
// DEFAULT call retains nothing, so the module's privacy rule is unchanged.
// ===========================================================================
static void test_cgnssinfo_keeps_the_matched_position_when_asked() {
  const std::string payload =
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n";
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(payload, /*keepFix=*/true);
  TEST_ASSERT_TRUE(info.fix);
  TEST_ASSERT_TRUE(info.qualityParsed);
  TEST_ASSERT_TRUE(info.coordinateValid);    // position + quality: ONE answer
  TEST_ASSERT_EQUAL_INT(1, info.coordForm);  // ddmm.mmmmm: the documented form
  TEST_ASSERT_TRUE(info.latitude > 40.999 && info.latitude < 41.001);
  TEST_ASSERT_TRUE(info.longitude > 28.999 && info.longitude < 29.001);
  TEST_ASSERT_TRUE(info.timePresent);
  TEST_ASSERT_TRUE(info.utcDate == "010124");
  TEST_ASSERT_TRUE(info.utcTime == "000000.0");
}

static void test_cgnssinfo_default_call_retains_no_position() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_TRUE(info.qualityParsed);
  TEST_ASSERT_FALSE(info.coordinateValid);  // the default keeps the privacy rule
  TEST_ASSERT_FALSE(info.timePresent);
  TEST_ASSERT_TRUE(info.latitude == 0.0);
  TEST_ASSERT_TRUE(info.longitude == 0.0);
}

static void test_cgnssinfo_keeps_the_decimal_form_position() {
  // The DECIMAL-degree coordinate form must be retained just as well as ddmm.mmmm.
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,41.0082736,N,29.0123456,E,010124,000000.0,50.6,"
      "0.000,0.000,2.000,0.800,1.400\r\n",
      /*keepFix=*/true);
  TEST_ASSERT_TRUE(info.qualityParsed);
  TEST_ASSERT_TRUE(info.coordinateValid);
  TEST_ASSERT_EQUAL_INT(2, info.coordForm);  // decimal degrees
  TEST_ASSERT_TRUE(info.latitude > 41.0082 && info.latitude < 41.0083);
  TEST_ASSERT_TRUE(info.longitude > 29.0123 && info.longitude < 29.0124);
  TEST_ASSERT_TRUE(info.timePresent);
}

static void test_cgnssinfo_no_position_is_retained_without_a_known_layout() {
  // A VALID quartet whose payload is not one of the documented layouts: the
  // quality stays unrecognised, so NO position may be handed out -- it could
  // never be paired with a quality check.
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,4100.0000,N,02900.0000,E,010124,000000.0,50.6,0.000,"
      "0.000,2.000,0.800,1.400\r\n",
      /*keepFix=*/true);
  TEST_ASSERT_TRUE(info.fix);               // the quartet itself is valid
  TEST_ASSERT_FALSE(info.qualityParsed);    // ... but the layout is NOT supported
  TEST_ASSERT_FALSE(info.coordinateValid);  // so NOTHING may be paired
  TEST_ASSERT_FALSE(info.timePresent);
}

static void test_cgnssinfo_keepfix_changes_nothing_else() {
  const std::string payload =
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n";
  const parsers::CgnssInfo plain = parsers::parseCgnssInfo(payload);
  const parsers::CgnssInfo kept = parsers::parseCgnssInfo(payload, true);
  // The parsing RESULT and every diagnostic are identical either way.
  TEST_ASSERT_EQUAL_INT(plain.fieldCount, kept.fieldCount);
  TEST_ASSERT_EQUAL_INT(plain.quartetIndex, kept.quartetIndex);
  TEST_ASSERT_EQUAL_INT(plain.fixMode, kept.fixMode);
  TEST_ASSERT_EQUAL_INT(plain.satsUsed, kept.satsUsed);
  TEST_ASSERT_TRUE(plain.pdop == kept.pdop);
  TEST_ASSERT_TRUE(plain.hdop == kept.hdop);
  TEST_ASSERT_TRUE(plain.diag == kept.diag);
  std::string r1;
  std::string r2;
  TEST_ASSERT_TRUE(parsers::cgnssQualityAccepted(plain, 3, 6, 2.5, 4.0, r1));
  TEST_ASSERT_TRUE(parsers::cgnssQualityAccepted(kept, 3, 6, 2.5, 4.0, r2));
  TEST_ASSERT_TRUE(r1 == r2);
}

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

static void test_cgnssinfo_finds_five_and_six_digit_precision_quartet() {
  // Variable leading metadata (integer constellation counts) then the quartet.
  const parsers::CgnssInfo five = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,8,5,3,3826.28853,N,02919.86731,E,230715,120000.0\r\nOK\r\n");
  TEST_ASSERT_TRUE(five.present);
  TEST_ASSERT_TRUE(five.fix);  // 5-digit fraction accepted

  const parsers::CgnssInfo six = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,3826.288531,N,02919.867312,E\r\nOK\r\n");
  TEST_ASSERT_TRUE(six.present);
  TEST_ASSERT_TRUE(six.fix);  // 6-digit fraction accepted
}

static void test_cgnssinfo_reason_never_contains_the_coordinate() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,9555.12345,N,02919.8673,E\r\nOK\r\n");
  TEST_ASSERT_TRUE(info.present);
  TEST_ASSERT_FALSE(info.fix);
  TEST_ASSERT_TRUE(info.reason.size() > 0);
  TEST_ASSERT_TRUE(info.reason.find("9555") == std::string::npos);
}

// The STANDARD A76XX layout:
//   <mode>,<GPS>,<GLO>,<BDO>,<quartet>,<date>,<UTC>,<alt>,<speed>,<course>,
//   <PDOP>,<HDOP>,<VDOP>. All coordinates here are SYNTHETIC.
static void test_cgnssinfo_standard_layout_quality_is_parsed() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_TRUE(info.present);
  TEST_ASSERT_TRUE(info.fix);
  TEST_ASSERT_TRUE(info.qualityParsed);
  TEST_ASSERT_TRUE(info.dopParsed);
  TEST_ASSERT_EQUAL_INT(3, info.fixMode);    // 3D, read from the FIRST field
  TEST_ASSERT_EQUAL_INT(18, info.satsUsed);  // GPS 12 + GLO 4 + BDO 2
  TEST_ASSERT_TRUE(nearlyEqual(info.pdop, 1.5, 1e-9));
  TEST_ASSERT_TRUE(nearlyEqual(info.hdop, 0.9, 1e-9));
  TEST_ASSERT_TRUE(nearlyEqual(info.vdop, 1.2, 1e-9));
}

// The FOREIGN / Galileo A76XX layout:
//   <mode>,<GPS>,<BDO>,<GLO>,<GAL>,<quartet>,...,<PDOP>,<HDOP>,<VDOP>.
// The GALILEO count MUST be added to the visible total (30, not 18).
static void test_cgnssinfo_foreign_galileo_layout_quality_is_parsed() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,6,4,8,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_TRUE(info.present);
  TEST_ASSERT_TRUE(info.fix);
  TEST_ASSERT_TRUE(info.qualityParsed);
  TEST_ASSERT_TRUE(info.dopParsed);
  TEST_ASSERT_EQUAL_INT(3, info.fixMode);
  TEST_ASSERT_EQUAL_INT(30, info.satsUsed);  // GPS 12 + BDO 6 + GLO 4 + GAL 8
  TEST_ASSERT_TRUE(nearlyEqual(info.pdop, 1.5, 1e-9));
  TEST_ASSERT_TRUE(nearlyEqual(info.hdop, 0.9, 1e-9));
}

// The DOMESTIC A76XX layout:
//   <mode>,<GPS>,<BDO>,<quartet>,...,<PDOP>,<HDOP>,<VDOP>,<valid-SVs>.
// The trailing <valid-SVs> is used when present and sane; otherwise the visible
// GPS + BEIDOU total is the safe fallback.
static void test_cgnssinfo_domestic_layout_uses_valid_svs() {
  const parsers::CgnssInfo used = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,5,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2,11\r\nOK\r\n");
  TEST_ASSERT_TRUE(used.fix);
  TEST_ASSERT_TRUE(used.qualityParsed);
  TEST_ASSERT_EQUAL_INT(3, used.fixMode);
  TEST_ASSERT_EQUAL_INT(11, used.satsUsed);  // valid-SVs, NOT 14 + 5
  TEST_ASSERT_TRUE(nearlyEqual(used.pdop, 1.5, 1e-9));
  TEST_ASSERT_TRUE(nearlyEqual(used.hdop, 0.9, 1e-9));
  TEST_ASSERT_TRUE(nearlyEqual(used.vdop, 1.2, 1e-9));

  // valid-SVs == 0 -> fall back to GPS + BEIDOU = 19.
  const parsers::CgnssInfo fallback = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,5,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2,0\r\nOK\r\n");
  TEST_ASSERT_TRUE(fallback.qualityParsed);
  TEST_ASSERT_EQUAL_INT(19, fallback.satsUsed);

  // valid-SVs absent -> fall back to GPS + BEIDOU = 19.
  const parsers::CgnssInfo absent = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,5,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_TRUE(absent.qualityParsed);
  TEST_ASSERT_EQUAL_INT(19, absent.satsUsed);
}

// The three layouts sit at DISTINCT validated-quartet indices (3 / 4 / 5), so a
// payload for one layout can never be parsed as another: the visible totals
// differ, and a malformed leading count is refused outright.
static void test_cgnssinfo_layouts_are_not_cross_accepted() {
  const parsers::CgnssInfo standard = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  const parsers::CgnssInfo foreign = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,6,4,8,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_EQUAL_INT(18, standard.satsUsed);
  TEST_ASSERT_EQUAL_INT(30, foreign.satsUsed);
  TEST_ASSERT_TRUE(standard.satsUsed != foreign.satsUsed);

  // A STANDARD-shaped payload whose GLONASS count is malformed (has a decimal
  // point) is NOT silently accepted: no layout may invent quality fields.
  const parsers::CgnssInfo malformed = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4.0,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,"
      "0.0,0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_TRUE(malformed.fix);  // the coordinate quartet is still valid
  TEST_ASSERT_FALSE(malformed.qualityParsed);
}

// The quality gate: 3D + >= 6 satellites + HDOP <= 2.5 + PDOP <= 4.0.
static void test_cgnssinfo_quality_gate_accepts_and_rejects() {
  std::string reason;
  const parsers::CgnssInfo good = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_TRUE(parsers::cgnssQualityAccepted(good, 3, 6, 2.5, 4.0, reason));

  const parsers::CgnssInfo lowSats = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,2,1,1,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_FALSE(
      parsers::cgnssQualityAccepted(lowSats, 3, 6, 2.5, 4.0, reason));

  const parsers::CgnssInfo highHdop = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,5.0,1.2\r\nOK\r\n");
  TEST_ASSERT_FALSE(
      parsers::cgnssQualityAccepted(highHdop, 3, 6, 2.5, 4.0, reason));

  const parsers::CgnssInfo highPdop = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,9.0,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_FALSE(
      parsers::cgnssQualityAccepted(highPdop, 3, 6, 2.5, 4.0, reason));

  const parsers::CgnssInfo not3d = parsers::parseCgnssInfo(
      "+CGNSSINFO: 2,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_FALSE(
      parsers::cgnssQualityAccepted(not3d, 3, 6, 2.5, 4.0, reason));

  // VDOP missing/empty must NOT reject an otherwise usable layout.
  const parsers::CgnssInfo noVdop = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,\r\nOK\r\n");
  TEST_ASSERT_TRUE(noVdop.qualityParsed);
  TEST_ASSERT_TRUE(parsers::cgnssQualityAccepted(noVdop, 3, 6, 2.5, 4.0, reason));
}

// THE REAL DEVICE: the FOREIGN/Galileo layout (mode + FOUR counts) but with one
// count field EMPTY ("not reported"). An empty count must NOT discard the layout;
// it contributes nothing to the reported (visible) total. Coordinates SYNTHETIC.
static void test_cgnssinfo_foreign_layout_with_empty_count_is_parsed() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,4100.0000,N,02900.0000,E,010124,000000.0,50.6,"
      "0.000,268.62,5.61,3.53,4.3\r\nOK\r\n");
  TEST_ASSERT_TRUE(info.present);
  TEST_ASSERT_TRUE(info.fix);
  TEST_ASSERT_TRUE(info.qualityParsed);
  TEST_ASSERT_TRUE(info.dopParsed);
  TEST_ASSERT_EQUAL_INT(3, info.fixMode);
  TEST_ASSERT_EQUAL_INT(29, info.satsUsed);  // 14 + (empty, ignored) + 5 + 10
  TEST_ASSERT_TRUE(nearlyEqual(info.pdop, 5.61, 1e-9));
  TEST_ASSERT_TRUE(nearlyEqual(info.hdop, 3.53, 1e-9));
  TEST_ASSERT_TRUE(nearlyEqual(info.vdop, 4.3, 1e-9));
}

// The SAME empty-count layout: a GOOD DOP is ACCEPTED; the MEASURED on-device DOP
// (PDOP 5.61 / HDOP 3.53) PARSES but is REJECTED -- a parser SUCCESS that is a
// genuine low-quality outcome, NOT a parse failure.
static void test_cgnssinfo_empty_count_gate_accepts_good_and_rejects_bad() {
  std::string reason;
  const parsers::CgnssInfo good = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,4100.0000,N,02900.0000,E,010124,000000.0,50.6,"
      "0.000,268.62,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_TRUE(good.qualityParsed);
  TEST_ASSERT_EQUAL_INT(29, good.satsUsed);
  TEST_ASSERT_TRUE(parsers::cgnssQualityAccepted(good, 3, 6, 2.5, 4.0, reason));

  const parsers::CgnssInfo lowQ = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,4100.0000,N,02900.0000,E,010124,000000.0,50.6,"
      "0.000,268.62,5.61,3.53,4.3\r\nOK\r\n");
  TEST_ASSERT_TRUE(lowQ.qualityParsed);  // PARSED ...
  TEST_ASSERT_FALSE(
      parsers::cgnssQualityAccepted(lowQ, 3, 6, 2.5, 4.0, reason));  // ... but low
}

// Empty / broken / overflowing fields must still be REJECTED.
static void test_cgnssinfo_empty_or_broken_counts_are_rejected() {
  std::string reason;
  // ALL counts empty -> nothing reported -> NOT accepted.
  const parsers::CgnssInfo allEmpty = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,,,,,4100.0000,N,02900.0000,E,010124,000000.0,50.6,0.000,"
      "268.62,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_TRUE(allEmpty.fix);
  TEST_ASSERT_FALSE(allEmpty.qualityParsed);
  TEST_ASSERT_FALSE(
      parsers::cgnssQualityAccepted(allEmpty, 3, 6, 2.5, 4.0, reason));

  // A NON-empty but BROKEN count (decimal point) -> rejected.
  const parsers::CgnssInfo broken = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,4.0,05,10,4100.0000,N,02900.0000,E,010124,000000.0,"
      "50.6,0.000,268.62,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_FALSE(broken.qualityParsed);

  // An OVERFLOWING count (>3 digits) -> rejected.
  const parsers::CgnssInfo over = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,1400,,05,10,4100.0000,N,02900.0000,E,010124,000000.0,50.6,"
      "0.000,268.62,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_FALSE(over.qualityParsed);

  // An empty PDOP/HDOP (MANDATORY) -> rejected.
  const parsers::CgnssInfo noDop = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,4100.0000,N,02900.0000,E,010124,000000.0,50.6,"
      "0.000,268.62,1.5,,1.2\r\nOK\r\n");
  TEST_ASSERT_FALSE(noDop.qualityParsed);
}

// The tracker passes the WHOLE AT response (command echo + CRLF). The parser must
// select the "+CGNSSINFO:" line (the echo "AT+CGNSSINFO" has no colon) and keep
// EMPTY fields ("not reported" count). Coordinates SYNTHETIC.
static void test_cgnssinfo_full_at_response_with_echo_is_parsed() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "AT+CGNSSINFO\r\n"
      "+CGNSSINFO: 3,14,,05,10,4100.0000,N,02900.0000,E,010124,000000.0,50.6,"
      "0.000,268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_TRUE(info.present);
  TEST_ASSERT_TRUE(info.qualityParsed);
  TEST_ASSERT_EQUAL_INT(29, info.satsUsed);
  TEST_ASSERT_EQUAL_INT(17, info.fieldCount);
  TEST_ASSERT_EQUAL_INT(5, info.quartetIndex);
  TEST_ASSERT_TRUE(info.diag.empty());
}

// A terminal-ERROR response (no "+CGNSSINFO:" line) is reported ABSENT.
static void test_cgnssinfo_terminal_error_response_is_absent() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo("ERROR\r\n");
  TEST_ASSERT_FALSE(info.present);
  TEST_ASSERT_FALSE(info.qualityParsed);
  TEST_ASSERT_TRUE(info.diag == "no-cgnssinfo-line");
}

// The coordinate-free diagnostic NAMES the failing stage (indices only).
static void test_cgnssinfo_diag_names_the_failing_stage() {
  // Empty PDOP/HDOP -> dop-rejected (indices + per-field status / DOP value).
  const parsers::CgnssInfo noDop = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,4100.0000,N,02900.0000,E,010124,000000.0,50.6,"
      "0.000,268.62,1.5,,1.2\r\n");
  TEST_ASSERT_FALSE(noDop.qualityParsed);
  TEST_ASSERT_TRUE(noDop.diag.rfind("dop-rejected(", 0) == 0);

  // All counts empty -> counts-all-empty.
  const parsers::CgnssInfo noCounts = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,,,,,4100.0000,N,02900.0000,E,010124,000000.0,50.6,0.000,"
      "268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_FALSE(noCounts.qualityParsed);
  TEST_ASSERT_TRUE(noCounts.diag == "counts-all-empty");

  // A quartet that is not at index 3, 4 or 5 (here q=2) -> unsupported layout.
  const parsers::CgnssInfo weird = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,4100.0000,N,02900.0000,E,010124,000000.0,50.6,0.000,"
      "268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_FALSE(weird.qualityParsed);
  TEST_ASSERT_TRUE(weird.diag.rfind("layout-unsupported(", 0) == 0);
}

// The DOP-rejection diagnostic names the TWO MANDATORY fields, each one's STATUS and,
// for a usable field, its DOP value -- so "no DOP trio" can be told apart from
// "empty", "non-numeric", "<= 0" and "> 50". Coordinate-free: the answered quartet
// is never echoed. SYNTHETIC payloads.
static void test_cgnssinfo_dop_rejection_diag_separates_field_status() {
  // STANDARD layout (q=4, DOP indices 13/14): PDOP EMPTY, HDOP present and usable.
  const parsers::CgnssInfo partial = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_FALSE(partial.dopParsed);
  TEST_ASSERT_TRUE(partial.countsParsed);  // mode + counts SURVIVE the rejection
  // Packed per-field status: PDOP empty (2), HDOP valid (1) -> 0x21, INDEPENDENT.
  TEST_ASSERT_EQUAL_UINT8(0x21u, partial.dopStatus);
  TEST_ASSERT_TRUE(
      partial.diag.rfind("dop-rejected(idx=13,14,pdop=empty,hdop=0.900000)", 0) ==
      0);

  // PDOP parsed but ABOVE the sanity bound -> gt50; HDOP still reported.
  const parsers::CgnssInfo huge = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,51.2,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_FALSE(huge.dopParsed);
  TEST_ASSERT_EQUAL_UINT8(0x51u, huge.dopStatus);  // PDOP > 50, HDOP valid
  TEST_ASSERT_TRUE(huge.diag.find("pdop=gt50") != std::string::npos);
  TEST_ASSERT_TRUE(huge.diag.find("hdop=0.900000") != std::string::npos);

  // Non-numeric PDOP with an EMPTY HDOP stays a DISTINCT pair (0x32).
  const parsers::CgnssInfo broken = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,x,,1.2\r\nOK\r\n");
  TEST_ASSERT_EQUAL_UINT8(0x32u, broken.dopStatus);

  // A MEASURED, accepted trio leaves the status UNKNOWN (0): the field says nothing
  // about a pair that was never classified field-by-field.
  const parsers::CgnssInfo good = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,12,4,2,4100.0000,N,02900.0000,E,010124,000000.0,50.0,0.0,"
      "0.0,1.5,0.9,1.2\r\nOK\r\n");
  TEST_ASSERT_TRUE(good.dopParsed);
  TEST_ASSERT_EQUAL_UINT8(0u, good.dopStatus);

  // No coordinate / date of the answer leaks into the diagnostic.
  TEST_ASSERT_TRUE(partial.diag.find("4100") == std::string::npos);
  TEST_ASSERT_TRUE(partial.diag.find("010124") == std::string::npos);
}

// The marker-ONLY candidate diagnostic separates the EXACT coordinate rule that
// failed, without exposing any value (digits are only COUNTED). SYNTHETIC.
static void test_cgnssinfo_quartet_subreason_is_reported() {
  auto infoOf = [](const char* lat, const char* ns, const char* lon,
                   const char* ew) {
    const std::string p = std::string("+CGNSSINFO: 3,14,,05,10,") + lat + "," +
                          ns + "," + lon + "," + ew +
                          ",010124,000000.0,50.0,0.0,0.0,1.5,0.9,1.2\r\n";
    return parsers::parseCgnssInfo(p);
  };

  const parsers::CgnssInfo miss = infoOf("", "N", "02900.0000", "E");
  TEST_ASSERT_EQUAL_INT(5, miss.candidateIndex);
  TEST_ASSERT_TRUE(miss.coordDiag.rfind("missing-coordinate", 0) == 0);

  const parsers::CgnssInfo badch = infoOf("4100.00a0", "N", "02900.0000", "E");
  TEST_ASSERT_TRUE(badch.coordDiag.rfind("invalid-character", 0) == 0);

  const parsers::CgnssInfo whole = infoOf("410.0000", "N", "02900.0000", "E");
  TEST_ASSERT_TRUE(whole.coordDiag.rfind("whole-digit-count", 0) == 0);

  const parsers::CgnssInfo frac = infoOf("4100.", "N", "02900.0000", "E");
  TEST_ASSERT_TRUE(frac.coordDiag.rfind("fraction-digit-count", 0) == 0);

  const parsers::CgnssInfo mins = infoOf("4199.0000", "N", "02900.0000", "E");
  TEST_ASSERT_TRUE(mins.coordDiag.rfind("minutes-range", 0) == 0);

  const parsers::CgnssInfo degs = infoOf("9500.0000", "N", "02900.0000", "E");
  TEST_ASSERT_TRUE(degs.coordDiag.rfind("degrees-range", 0) == 0);

  // Longitude rule failure (lat valid, lon whole-digit-count).
  const parsers::CgnssInfo lon = infoOf("4100.0000", "N", "0290.0000", "E");
  TEST_ASSERT_TRUE(lon.coordDiag.rfind("whole-digit-count", 0) == 0);
  TEST_ASSERT_TRUE(lon.coordDiag.find("field=lon") != std::string::npos);

  // No valid N/S + E/W pair at all -> invalid-marker (no candidate).
  const parsers::CgnssInfo marker = infoOf("4100.0000", "n", "02900.0000", "e");
  TEST_ASSERT_EQUAL_INT(-1, marker.candidateIndex);
  TEST_ASSERT_TRUE(marker.coordDiag == "invalid-marker");
}

// A build that reports DECIMAL DEGREES (2 whole + 7 fraction digits) is accepted
// when BOTH coordinates use that form. SYNTHETIC.
static void test_cgnssinfo_decimal_degrees_are_parsed() {
  const parsers::CgnssInfo info = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,41.0082736,N,29.0123456,E,010124,000000.0,50.6,"
      "0.000,268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_TRUE(info.fix);
  TEST_ASSERT_TRUE(info.qualityParsed);
  TEST_ASSERT_EQUAL_INT(3, info.fixMode);
  TEST_ASSERT_EQUAL_INT(29, info.satsUsed);
  TEST_ASSERT_TRUE(nearlyEqual(info.pdop, 1.5, 1e-9));
  TEST_ASSERT_TRUE(nearlyEqual(info.hdop, 0.9, 1e-9));
}

// Decimal-degree signs (S/W) and the inclusive/exclusive boundary values.
static void test_cgnssinfo_decimal_degrees_signs_and_bounds() {
  const parsers::CgnssInfo sw = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,33.0,S,151.0,W,010124,000000.0,50.6,0.000,"
      "268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_TRUE(sw.qualityParsed);
  const parsers::CgnssInfo max = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,90.0,N,180.0,E,010124,000000.0,50.6,0.000,"
      "268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_TRUE(max.qualityParsed);
  const parsers::CgnssInfo latBad = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,90.5,N,29.0,E,010124,000000.0,50.6,0.000,"
      "268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_FALSE(latBad.fix);
  const parsers::CgnssInfo lonBad = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,41.0,N,180.5,E,010124,000000.0,50.6,0.000,"
      "268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_FALSE(lonBad.fix);
}

// A MIXED pair (one ddmm, one decimal) is NEVER guessed -> no quartet.
static void test_cgnssinfo_mixed_coordinate_forms_are_rejected() {
  const parsers::CgnssInfo latDdmm = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,4100.0000,N,29.0123456,E,010124,000000.0,50.6,"
      "0.000,268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_FALSE(latDdmm.fix);
  const parsers::CgnssInfo latDec = parsers::parseCgnssInfo(
      "+CGNSSINFO: 3,14,,05,10,41.0082736,N,02900.0000,E,010124,000000.0,50.6,"
      "0.000,268.62,1.5,0.9,1.2\r\n");
  TEST_ASSERT_FALSE(latDec.fix);
}

// Broken decimal-degree values are rejected (no dot, sign, letters, >9 frac).
static void test_cgnssinfo_broken_decimal_degrees_are_rejected() {
  auto of = [](const char* lat) {
    return parsers::parseCgnssInfo(
        std::string("+CGNSSINFO: 3,14,,05,10,") + lat +
        ",N,29.0,E,010124,000000.0,50.6,0.000,268.62,1.5,0.9,1.2\r\n");
  };
  TEST_ASSERT_FALSE(of("41").fix);             // no decimal point
  TEST_ASSERT_FALSE(of("-41.0").fix);          // sign
  TEST_ASSERT_FALSE(of("41.00a0").fix);        // letters
  TEST_ASSERT_FALSE(of("41.1234567890").fix);  // 10 fraction digits
}

// ===========================================================================
// NMEA -- GGA / GSV / RMC summary
// ===========================================================================
static void test_nmea_gga_reports_fix_and_satellites_used() {
  parsers::NmeaSummary summary;
  parsers::parseNmeaLine(
      "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,", summary);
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
      "$GPGGA,123519,4807.038,N,01131.000,E,0,00,0.9,545.4,M,46.9,M,,", summary);
  TEST_ASSERT_TRUE(summary.sawGga);
  TEST_ASSERT_FALSE(summary.fix);
  TEST_ASSERT_TRUE(summary.satellitesUsedValid);
  TEST_ASSERT_EQUAL_INT(0, summary.satellitesUsed);
}

static void test_nmea_gsv_counts_unique_in_view_satellites() {
  parsers::NmeaSummary summary;
  parsers::parseNmeaLine(
      "$GPGSV,3,1,11,03,03,111,00,04,15,270,00,06,01,010,00,13,06,292,00",
      summary);
  parsers::parseNmeaLine("$GPGSV,3,2,09,15,10,200,00", summary);
  TEST_ASSERT_TRUE(summary.sawGsv);
  TEST_ASSERT_TRUE(summary.satellitesInViewValid);
  // Unique PRNs 03, 04, 06, 13 and 15 -> 5, NOT the largest header (11).
  TEST_ASSERT_EQUAL_INT(5, summary.satellitesInView);
  TEST_ASSERT_FALSE(summary.fix);  // GSV alone is not a fix
}

static void test_nmea_rmc_active_is_fix_and_void_is_not() {
  parsers::NmeaSummary active;
  parsers::parseNmeaLine(
      "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W", active);
  TEST_ASSERT_TRUE(active.sawRmc);
  TEST_ASSERT_TRUE(active.fix);

  parsers::NmeaSummary voidFix;
  parsers::parseNmeaLine(
      "$GPRMC,123519,V,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W", voidFix);
  TEST_ASSERT_TRUE(voidFix.sawRmc);
  TEST_ASSERT_FALSE(voidFix.fix);
}

static void test_nmea_ignores_non_nmea_and_unknown_sentence_types() {
  parsers::NmeaSummary summary;
  parsers::parseNmeaLine("hello world", summary);
  parsers::parseNmeaLine("$GPTXT,01,01,02,hello", summary);  // unknown TYPE
  parsers::parseNmeaLine("+CGPSINFO: ,,,,,,,,", summary);
  TEST_ASSERT_EQUAL_INT(0, summary.sentenceCount);
  TEST_ASSERT_FALSE(summary.sawGga);
  TEST_ASSERT_FALSE(summary.sawGsv);
  TEST_ASSERT_FALSE(summary.sawRmc);
  TEST_ASSERT_FALSE(summary.sawGsa);
  TEST_ASSERT_FALSE(summary.fix);
}

static void test_nmea_over_long_satellite_field_is_not_wrapped() {
  parsers::NmeaSummary summary;
  // No checksum: the sentence is processed and only the FIELD is rejected.
  parsers::parseNmeaLine("$GPGSV,1,1,99999999999999999999,x", summary);
  TEST_ASSERT_TRUE(summary.sawGsv);
  TEST_ASSERT_FALSE(summary.satellitesInViewValid);  // rejected, never wrapped
  TEST_ASSERT_EQUAL_INT(-1, summary.satellitesInView);
}

static void test_nmea_multiline_combines_gga_gsv_rmc() {
  const std::string block =
      "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,\r\n"
      "$GPGSV,3,1,11,03,03,111,00,04,15,270,00,06,01,010,00,13,06,292,00\r\n"
      "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W\r\n";
  const parsers::NmeaSummary summary = parsers::parseNmea(block);
  TEST_ASSERT_TRUE(summary.sawGga);
  TEST_ASSERT_TRUE(summary.sawGsv);
  TEST_ASSERT_TRUE(summary.sawRmc);
  TEST_ASSERT_EQUAL_INT(3, summary.sentenceCount);
  TEST_ASSERT_TRUE(summary.fix);
  TEST_ASSERT_TRUE(summary.satellitesInViewValid);
  // The single GSV sentence lists 4 unique PRNs (03, 04, 06, 13).
  TEST_ASSERT_EQUAL_INT(4, summary.satellitesInView);
  TEST_ASSERT_TRUE(summary.satellitesUsedValid);
  TEST_ASSERT_EQUAL_INT(8, summary.satellitesUsed);
}

// GGA carries its own HDOP (field 8): kept as a value, never averaged.
static void test_nmea_gga_hdop_and_time_are_recorded() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine(
      "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,", s);
  TEST_ASSERT_TRUE(s.sawGga);
  TEST_ASSERT_TRUE(s.fix);
  TEST_ASSERT_TRUE(s.ggaHasUtc);
  TEST_ASSERT_TRUE(s.ggaHdopValid);
  TEST_ASSERT_TRUE(nearlyEqual(s.ggaHdop, 0.9, 1e-9));
  TEST_ASSERT_EQUAL_INT(8, s.satellitesUsed);
}

static void test_nmea_gga_empty_hdop_is_not_a_value() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine(
      "$GPGGA,123519,4807.038,N,01131.000,E,1,08,,545.4,M,46.9,M,,", s);
  TEST_ASSERT_TRUE(s.sawGga);
  TEST_ASSERT_FALSE(s.ggaHdopValid);  // empty HDOP is NOT a value
}

// GSA: fix type + PDOP/HDOP/VDOP, parsed from the documented field positions.
static void test_nmea_gsa_parses_fixtype_and_dop() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine("$GPGSA,A,3,04,05,,09,12,,,,,,,,1.8,1.0,1.5", s);
  TEST_ASSERT_TRUE(s.sawGsa);
  TEST_ASSERT_EQUAL_INT(1, s.gsaCount);
  const parsers::NmeaSummary::GsaEntry& g = s.gsa[0];
  TEST_ASSERT_EQUAL_STRING("GP", g.talker);
  TEST_ASSERT_TRUE(g.fixTypeValid);
  TEST_ASSERT_EQUAL_INT(3, g.fixType);
  TEST_ASSERT_TRUE(g.pdopValid);
  TEST_ASSERT_TRUE(nearlyEqual(g.pdop, 1.8, 1e-9));
  TEST_ASSERT_TRUE(g.hdopValid);
  TEST_ASSERT_TRUE(nearlyEqual(g.hdop, 1.0, 1e-9));
  TEST_ASSERT_TRUE(g.vdopValid);
  TEST_ASSERT_TRUE(nearlyEqual(g.vdop, 1.5, 1e-9));
  TEST_ASSERT_EQUAL_INT(-1, g.systemId);  // no NMEA 4.1 system-ID field
}

// NMEA 4.1: the OPTIONAL system-ID is the LAST field, AFTER VDOP.
static void test_nmea_gsa_reads_the_optional_system_id() {
  parsers::NmeaSummary gps;
  parsers::parseNmeaLine("$GPGSA,A,3,04,05,,09,12,,,,,,,,1.8,1.0,1.5,1", gps);
  TEST_ASSERT_EQUAL_INT(1, gps.gsaCount);
  TEST_ASSERT_EQUAL_INT(1, gps.gsa[0].systemId);

  parsers::NmeaSummary gal;
  parsers::parseNmeaLine("$GAGSA,A,3,04,05,,09,12,,,,,,,,1.8,1.0,1.5,3", gal);
  TEST_ASSERT_EQUAL_STRING("GA", gal.gsa[0].talker);
  TEST_ASSERT_EQUAL_INT(3, gal.gsa[0].systemId);
}

// Different systems are kept SEPARATE (never merged/averaged); a repeat for the
// SAME talker UPDATES its own entry.
static void test_nmea_gsa_systems_are_kept_separate_and_never_averaged() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine("$GPGSA,A,3,04,05,,09,12,,,,,,,,5.0,2.0,4.0", s);
  parsers::parseNmeaLine("$GLGSA,A,3,01,02,,03,04,,,,,,,,15.0,13.0,16.0", s);
  TEST_ASSERT_EQUAL_INT(2, s.gsaCount);
  TEST_ASSERT_EQUAL_STRING("GP", s.gsa[0].talker);
  TEST_ASSERT_TRUE(nearlyEqual(s.gsa[0].pdop, 5.0, 1e-9));
  TEST_ASSERT_EQUAL_STRING("GL", s.gsa[1].talker);
  TEST_ASSERT_TRUE(nearlyEqual(s.gsa[1].pdop, 15.0, 1e-9));

  parsers::parseNmeaLine("$GPGSA,A,3,04,05,,09,12,,,,,,,,6.0,2.5,5.0", s);
  TEST_ASSERT_EQUAL_INT(2, s.gsaCount);  // still 2 DISTINCT systems
  TEST_ASSERT_TRUE(nearlyEqual(s.gsa[0].pdop, 6.0, 1e-9));  // updated in place
}

static void test_nmea_gsa_empty_and_invalid_fields_leave_flags_false() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine("$GPGSA,A,1,04,05,,09,12,,,,,,,,,,,", s);
  TEST_ASSERT_EQUAL_INT(1, s.gsaCount);
  TEST_ASSERT_TRUE(s.gsa[0].fixTypeValid);
  TEST_ASSERT_EQUAL_INT(1, s.gsa[0].fixType);  // '1' = no fix
  TEST_ASSERT_FALSE(s.gsa[0].pdopValid);
  TEST_ASSERT_FALSE(s.gsa[0].hdopValid);
  TEST_ASSERT_FALSE(s.gsa[0].vdopValid);
}

// A checksum that is PRESENT and CORRECT is accepted.
static void test_nmea_correct_checksum_is_accepted() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine(
      "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47", s);
  TEST_ASSERT_TRUE(s.sawGga);
  TEST_ASSERT_EQUAL_INT(0, s.badChecksumCount);
}

// A checksum that is PRESENT but WRONG rejects the whole sentence.
static void test_nmea_bad_checksum_rejects_the_sentence() {
  parsers::NmeaSummary s;
  // The correct checksum for this GGA is 47; 48 is deliberately WRONG.
  parsers::parseNmeaLine(
      "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*48", s);
  TEST_ASSERT_FALSE(s.sawGga);  // rejected
  TEST_ASSERT_EQUAL_INT(1, s.badChecksumCount);
  TEST_ASSERT_EQUAL_INT(0, s.sentenceCount);
}

static void test_nmea_absent_checksum_is_still_processed() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine("$GPGSA,A,3,04,05,,09,12,,,,,,,,1.8,1.0,1.5", s);
  TEST_ASSERT_TRUE(s.sawGsa);
  TEST_ASSERT_EQUAL_INT(0, s.badChecksumCount);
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

// ===========================================================================
// GNSS antenna / configuration READ-ONLY query parsers
// ===========================================================================
static void test_switch_value_on_off_and_unknown() {
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::SwitchState::On,
      (int)parsers::parseSwitchValue("+CVAUXS: 1\r\nOK\r\n", "+CVAUXS:"));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::SwitchState::Off,
      (int)parsers::parseSwitchValue("+CVAUXS: 0\r\nOK\r\n", "+CVAUXS:"));
  // Missing line, empty field, out-of-range and non-numeric -> UNKNOWN.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::SwitchState::Unknown,
      (int)parsers::parseSwitchValue("OK\r\n", "+CVAUXS:"));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::SwitchState::Unknown,
      (int)parsers::parseSwitchValue("+CVAUXS: \r\nOK\r\n", "+CVAUXS:"));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::SwitchState::Unknown,
      (int)parsers::parseSwitchValue("+CVAUXS: 2\r\nOK\r\n", "+CVAUXS:"));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::SwitchState::Unknown,
      (int)parsers::parseSwitchValue("+CVAUXS: x\r\nOK\r\n", "+CVAUXS:"));
}

static void test_urc_int_parses_first_field_and_flags_bad_values() {
  const parsers::UrcInt v = parsers::parseUrcInt("+CVAUXV: 3300\r\nOK\r\n", "+CVAUXV:");
  TEST_ASSERT_TRUE(v.present);
  TEST_ASSERT_TRUE(v.parsed);
  TEST_ASSERT_EQUAL_INT(3300, v.value);

  // Present but non-numeric -> parsed false, value stays -1 (never 0).
  const parsers::UrcInt bad = parsers::parseUrcInt("+CVAUXV: abc\r\nOK\r\n", "+CVAUXV:");
  TEST_ASSERT_TRUE(bad.present);
  TEST_ASSERT_FALSE(bad.parsed);
  TEST_ASSERT_EQUAL_INT(-1, bad.value);

  // Over-long run must be rejected, not wrapped.
  const parsers::UrcInt over = parsers::parseUrcInt(
      "+CVAUXV: 99999999999999999999\r\nOK\r\n", "+CVAUXV:");
  TEST_ASSERT_TRUE(over.present);
  TEST_ASSERT_FALSE(over.parsed);
  TEST_ASSERT_EQUAL_INT(-1, over.value);

  // Missing line -> present false.
  const parsers::UrcInt none = parsers::parseUrcInt("OK\r\n", "+CVAUXV:");
  TEST_ASSERT_FALSE(none.present);
  TEST_ASSERT_FALSE(none.parsed);

  // Only the FIRST field is read (multi-field answers).
  const parsers::UrcInt first =
      parsers::parseUrcInt("+CGNSSMODE: 15,1,1\r\nOK\r\n", "+CGNSSMODE:");
  TEST_ASSERT_TRUE(first.parsed);
  TEST_ASSERT_EQUAL_INT(15, first.value);
}

static void test_urc_text_parses_payload_and_strips_quotes() {
  const parsers::UrcText t = parsers::parseUrcText(
      "+CGNSSNMEA: GGA,GLL,GSV,GSA,RMC\r\nOK\r\n", "+CGNSSNMEA:");
  TEST_ASSERT_TRUE(t.present);
  TEST_ASSERT_EQUAL_STRING("GGA,GLL,GSV,GSA,RMC", t.text.c_str());

  const parsers::UrcText quoted =
      parsers::parseUrcText("+CGNSSPROD: \"A7670 GNSS 1.0\"\r\nOK\r\n", "+CGNSSPROD:");
  TEST_ASSERT_TRUE(quoted.present);
  TEST_ASSERT_EQUAL_STRING("A7670 GNSS 1.0", quoted.text.c_str());

  // Missing line -> present false.
  const parsers::UrcText none = parsers::parseUrcText("OK\r\n", "+CGNSSPROD:");
  TEST_ASSERT_FALSE(none.present);

  // Empty payload -> present true, empty text.
  const parsers::UrcText empty =
      parsers::parseUrcText("+CGNSSNMEA:\r\nOK\r\n", "+CGNSSNMEA:");
  TEST_ASSERT_TRUE(empty.present);
  TEST_ASSERT_TRUE(empty.text.empty());
}

// ===========================================================================
// NMEA signal strength (GSV C/N0) and per-constellation counts
//
// This is what separates "in view" from "usable": a satellite with a C/N0 of 0
// is in view but carries no usable signal.
// ===========================================================================
static void test_gsv_signal_strength_is_measured() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine(
      "$GPGSV,3,1,11,03,03,111,40,04,15,270,35,06,01,010,00,13,06,292,22", s);
  TEST_ASSERT_TRUE(s.sawGsv);
  TEST_ASSERT_TRUE(s.hasSignalData);
  TEST_ASSERT_EQUAL_INT(3, s.satellitesWithSignal);  // 40, 35, 22 (00 ignored)
  TEST_ASSERT_TRUE(s.maxSnrValid);
  TEST_ASSERT_EQUAL_INT(40, s.maxSnr);
  TEST_ASSERT_TRUE(s.avgSnrValid);
  TEST_ASSERT_EQUAL_INT(32, s.avgSnr);  // (40+35+22)/3 = 32 (integer)
  TEST_ASSERT_TRUE(s.gpsInViewValid);
  // Four PRNs are listed, so four GPS satellites are in view (PRN 06 has no C/N0
  // but is still in view); the header "11" is NOT used for the count.
  TEST_ASSERT_EQUAL_INT(4, s.gpsInView);
  TEST_ASSERT_EQUAL_INT(4, s.satellitesInView);
}

static void test_gsv_all_zero_signal_reports_no_signal_data() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine("$GPGSV,1,1,09,01,10,100,00,02,20,200,00", s);
  TEST_ASSERT_TRUE(s.sawGsv);
  TEST_ASSERT_FALSE(s.hasSignalData);
  TEST_ASSERT_EQUAL_INT(0, s.satellitesWithSignal);
  TEST_ASSERT_FALSE(s.maxSnrValid);
  TEST_ASSERT_FALSE(s.avgSnrValid);
  // Two unique PRNs are in view even though neither carries a signal.
  TEST_ASSERT_EQUAL_INT(2, s.satellitesInView);
}

static void test_gsv_per_constellation_counts() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine("$GPGSV,1,1,05,01,10,100,20", s);
  parsers::parseNmeaLine("$GLGSV,1,1,07,02,20,200,30", s);
  parsers::parseNmeaLine("$GBGSV,1,1,03,03,30,300,25", s);
  parsers::parseNmeaLine("$GAGSV,1,1,04,04,40,400,35", s);
  // Each sentence lists exactly ONE unique PRN; the counts come from the table,
  // not from the (larger) per-constellation headers.
  TEST_ASSERT_TRUE(s.gpsInViewValid);
  TEST_ASSERT_EQUAL_INT(1, s.gpsInView);
  TEST_ASSERT_TRUE(s.glonassInViewValid);
  TEST_ASSERT_EQUAL_INT(1, s.glonassInView);
  TEST_ASSERT_TRUE(s.beidouInViewValid);
  TEST_ASSERT_EQUAL_INT(1, s.beidouInView);
  TEST_ASSERT_TRUE(s.galileoInViewValid);
  TEST_ASSERT_EQUAL_INT(1, s.galileoInView);
  TEST_ASSERT_EQUAL_INT(4, s.satellitesInView);  // unique sum, one per constellation
}

// ===========================================================================
// Real-hardware values (2026-10-05): CVAUXS=1, CVAUXV=3000, CGNSSMODE=3,
// CGNSSNMEA=1,0,1,1,1,0,0,0, CGPSNMEARATE=1
// ===========================================================================
static void test_switch_value_real_hardware_cvauxs_is_on() {
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::SwitchState::On,
      (int)parsers::parseSwitchValue("+CVAUXS: 1\r\nOK\r\n", "+CVAUXS:"));
}

static void test_urc_int_real_hardware_values() {
  const parsers::UrcInt volt =
      parsers::parseUrcInt("+CVAUXV: 3000\r\nOK\r\n", "+CVAUXV:");
  TEST_ASSERT_TRUE(volt.parsed);
  TEST_ASSERT_EQUAL_INT(3000, volt.value);

  const parsers::UrcInt mode =
      parsers::parseUrcInt("+CGNSSMODE: 3\r\nOK\r\n", "+CGNSSMODE:");
  TEST_ASSERT_TRUE(mode.parsed);
  TEST_ASSERT_EQUAL_INT(3, mode.value);

  const parsers::UrcInt rate =
      parsers::parseUrcInt("+CGPSNMEARATE: 1\r\nOK\r\n", "+CGPSNMEARATE:");
  TEST_ASSERT_TRUE(rate.parsed);
  TEST_ASSERT_EQUAL_INT(1, rate.value);
}

static void test_urc_text_real_hardware_cgnssnmea_list() {
  const parsers::UrcText t = parsers::parseUrcText(
      "+CGNSSNMEA: 1,0,1,1,1,0,0,0\r\nOK\r\n", "+CGNSSNMEA:");
  TEST_ASSERT_TRUE(t.present);
  TEST_ASSERT_EQUAL_STRING("1,0,1,1,1,0,0,0", t.text.c_str());
}

// ===========================================================================
// Diagnostic summary resolution: a LATER desynchronisation must NOT downgrade an
// already-measured result to SKIP.
// ===========================================================================
static void test_resolve_keeps_measured_pass_despite_later_desync() {
  // A PASS/FAIL that was already measured is preserved even though a later
  // command desynchronised the channel.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::CheckOutcome::Pass,
      (int)parsers::resolveCheckOutcome(true, true, true, parsers::CheckOutcome::Pass));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::CheckOutcome::Fail,
      (int)parsers::resolveCheckOutcome(true, true, true, parsers::CheckOutcome::Fail));
}

static void test_resolve_skips_only_checks_never_reached() {
  // Never reached -> SKIP, even when the channel is desynchronised.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::CheckOutcome::Skip,
      (int)parsers::resolveCheckOutcome(false, false, true, parsers::CheckOutcome::Pass));
  // Reached but cut short by the desync -> UNKNOWN (not SKIP, not a false PASS).
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::CheckOutcome::Unknown,
      (int)parsers::resolveCheckOutcome(true, false, true, parsers::CheckOutcome::Pass));
  // Reached and completed with no desync -> the measured outcome.
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::CheckOutcome::Pass,
      (int)parsers::resolveCheckOutcome(true, true, false, parsers::CheckOutcome::Pass));
  TEST_ASSERT_EQUAL_INT(
      (int)parsers::CheckOutcome::Unknown,
      (int)parsers::resolveCheckOutcome(true, true, false, parsers::CheckOutcome::Unknown));
}

// ===========================================================================
// NMEA signal: UNIQUE-satellite counting (identity = constellation + PRN)
//
// Regression for the real-hardware "satellites with a signal: 60" bug: the same
// satellites were re-counted on every repeated GSV cycle.
// ===========================================================================
static void test_gsv_repeated_cycle_does_not_double_count() {
  parsers::NmeaSummary s;
  const char* cycle =
      "$GPGSV,3,1,08,01,10,100,30,02,20,200,25,03,30,300,20,04,40,400,15";
  parsers::parseNmeaLine(cycle, s);
  parsers::parseNmeaLine(cycle, s);
  parsers::parseNmeaLine(cycle, s);
  TEST_ASSERT_EQUAL_INT(4, s.satellitesWithSignal);  // 4 unique, NOT 12
  TEST_ASSERT_EQUAL_INT(4, s.trackedSatCount);
  TEST_ASSERT_EQUAL_INT(4, s.satellitesInView);
}

static void test_gsv_higher_cn0_updates_the_same_satellite() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine("$GPGSV,1,1,01,07,10,100,12", s);
  TEST_ASSERT_EQUAL_INT(1, s.satellitesWithSignal);
  TEST_ASSERT_EQUAL_INT(12, s.maxSnr);
  // A repeat with a HIGHER C/N0 updates the stored maximum...
  parsers::parseNmeaLine("$GPGSV,1,1,01,07,10,100,41", s);
  TEST_ASSERT_EQUAL_INT(1, s.satellitesWithSignal);  // still one unique satellite
  TEST_ASSERT_EQUAL_INT(41, s.maxSnr);
  TEST_ASSERT_EQUAL_INT(41, s.avgSnr);
  // ...and a later LOWER value must not lower it.
  parsers::parseNmeaLine("$GPGSV,1,1,01,07,10,100,05", s);
  TEST_ASSERT_EQUAL_INT(1, s.satellitesWithSignal);
  TEST_ASSERT_EQUAL_INT(41, s.maxSnr);
}

static void test_gsv_same_prn_in_different_constellations_is_separate() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine("$GPGSV,1,1,01,05,10,100,30", s);  // GPS PRN 05
  parsers::parseNmeaLine("$GLGSV,1,1,01,05,10,100,40", s);  // GLONASS PRN 05
  TEST_ASSERT_EQUAL_INT(2, s.satellitesWithSignal);  // two DIFFERENT satellites
  TEST_ASSERT_EQUAL_INT(40, s.maxSnr);
  TEST_ASSERT_EQUAL_INT(35, s.avgSnr);  // (30+40)/2
}

static void test_gsv_empty_or_zero_cn0_is_not_a_signal() {
  parsers::NmeaSummary s;
  // PRN 01: empty C/N0; PRN 02: 00; PRN 03: 25 (the only real signal).
  parsers::parseNmeaLine("$GPGSV,1,1,03,01,10,100,,02,20,200,00,03,30,300,25", s);
  TEST_ASSERT_TRUE(s.sawGsv);
  TEST_ASSERT_TRUE(s.hasSignalData);
  TEST_ASSERT_EQUAL_INT(1, s.satellitesWithSignal);
  TEST_ASSERT_EQUAL_INT(25, s.maxSnr);
}

static void test_gsv_multi_sentence_repeated_unique_count_and_stats() {
  parsers::NmeaSummary s;
  // Cycle 1: two sentences, four satellites (PRN 04 has no signal yet).
  parsers::parseNmeaLine("$GPGSV,2,1,04,01,10,100,40,02,20,200,30", s);
  parsers::parseNmeaLine("$GPGSV,2,2,04,03,30,300,20,04,40,400,00", s);
  TEST_ASSERT_EQUAL_INT(3, s.satellitesWithSignal);  // 01, 02, 03
  TEST_ASSERT_EQUAL_INT(40, s.maxSnr);
  TEST_ASSERT_EQUAL_INT(30, s.avgSnr);  // (40+30+20)/3
  // Cycle 2: same satellites again (PRN 04 now carries a signal).
  parsers::parseNmeaLine("$GPGSV,2,1,04,01,10,100,45,02,20,200,35", s);
  parsers::parseNmeaLine("$GPGSV,2,2,04,03,30,300,25,04,40,400,50", s);
  TEST_ASSERT_EQUAL_INT(4, s.satellitesWithSignal);  // still 4 unique
  TEST_ASSERT_EQUAL_INT(50, s.maxSnr);  // PRN 04 now carries 50 (highest)
  TEST_ASSERT_EQUAL_INT(38, s.avgSnr);  // (45+35+25+50)/4 = 155/4 = 38
}

static void test_gsv_signal_count_never_exceeds_satellites_in_view() {
  parsers::NmeaSummary s;
  // 8 satellites in view, reported over two sentences and repeated twice.
  const char* s1 =
      "$GPGSV,2,1,08,01,10,100,30,02,20,200,31,03,30,300,32,04,40,400,33";
  const char* s2 =
      "$GPGSV,2,2,08,05,10,100,34,06,20,200,35,07,30,300,36,08,40,400,37";
  parsers::parseNmeaLine(s1, s);
  parsers::parseNmeaLine(s2, s);
  parsers::parseNmeaLine(s1, s);
  parsers::parseNmeaLine(s2, s);
  TEST_ASSERT_TRUE(s.satellitesInViewValid);
  TEST_ASSERT_EQUAL_INT(8, s.satellitesInView);
  TEST_ASSERT_EQUAL_INT(8, s.satellitesWithSignal);
  TEST_ASSERT_TRUE(s.satellitesWithSignal <= s.satellitesInView);
}

// ===========================================================================
// NMEA -- multi-constellation "satellites in view" TOTAL
//
// The real-hardware bug: GPS=5 and GLONASS=3 were reported as "in view: 5"
// because the code kept the LARGEST single constellation header. Every GSV
// satellite is now tracked UNIQUELY by (constellation + PRN) and the total is
// their sum -> 8.
// ===========================================================================
static void test_nmea_in_view_total_sums_across_constellations() {
  parsers::NmeaSummary s;
  // GPS: five unique PRNs (01..05) over two sentences.
  parsers::parseNmeaLine(
      "$GPGSV,2,1,05,01,10,100,30,02,20,200,31,03,30,300,32,04,40,400,33", s);
  parsers::parseNmeaLine("$GPGSV,2,2,05,05,50,500,34", s);
  // GLONASS: three unique PRNs (11..13).
  parsers::parseNmeaLine(
      "$GLGSV,1,1,03,11,10,100,35,12,20,200,36,13,30,300,37", s);
  TEST_ASSERT_TRUE(s.satellitesInViewValid);
  TEST_ASSERT_EQUAL_INT(8, s.satellitesInView);  // 5 + 3, NOT the max header
  TEST_ASSERT_EQUAL_INT(5, s.gpsInView);
  TEST_ASSERT_EQUAL_INT(3, s.glonassInView);
  TEST_ASSERT_EQUAL_INT(8, s.satellitesWithSignal);
  TEST_ASSERT_TRUE(s.satellitesWithSignal <= s.satellitesInView);
}

static void test_nmea_gb_and_bd_share_one_beidou_key() {
  parsers::NmeaSummary s;
  // The same BeiDou PRN 07 arriving as GB and as BD must be ONE satellite.
  parsers::parseNmeaLine("$GBGSV,1,1,01,07,10,100,30", s);
  parsers::parseNmeaLine("$BDGSV,1,1,01,07,10,100,40", s);
  TEST_ASSERT_EQUAL_INT(1, s.beidouInView);
  TEST_ASSERT_EQUAL_INT(1, s.satellitesInView);
  TEST_ASSERT_EQUAL_INT(40, s.maxSnr);  // highest C/N0 kept across the aliases
}

static void test_nmea_repeated_gsv_cycle_does_not_inflate_in_view() {
  parsers::NmeaSummary s;
  const char* cycle =
      "$GPGSV,1,1,05,01,10,100,30,02,20,200,31,03,30,300,00,04,40,400,33,05,50,500,00";
  parsers::parseNmeaLine(cycle, s);
  parsers::parseNmeaLine(cycle, s);
  parsers::parseNmeaLine(cycle, s);
  TEST_ASSERT_EQUAL_INT(5, s.satellitesInView);  // NOT 15
  TEST_ASSERT_EQUAL_INT(3, s.satellitesWithSignal);
}

static void test_nmea_signal_less_prn_is_in_view_but_not_with_signal() {
  parsers::NmeaSummary s;
  // PRN 01 has an EMPTY C/N0 and PRN 02 has C/N0 00: both are in view, neither
  // carries a usable signal.
  parsers::parseNmeaLine("$GPGSV,1,1,02,01,10,100,,02,20,200,00", s);
  TEST_ASSERT_TRUE(s.satellitesInViewValid);
  TEST_ASSERT_EQUAL_INT(2, s.satellitesInView);
  TEST_ASSERT_EQUAL_INT(0, s.satellitesWithSignal);
  TEST_ASSERT_FALSE(s.hasSignalData);
}

static void test_nmea_with_signal_never_exceeds_in_view() {
  parsers::NmeaSummary s;
  parsers::parseNmeaLine(
      "$GPGSV,1,1,04,01,10,100,30,02,20,200,00,03,30,300,,04,40,400,45", s);
  TEST_ASSERT_EQUAL_INT(4, s.satellitesInView);
  TEST_ASSERT_EQUAL_INT(2, s.satellitesWithSignal);  // only PRN 01 and PRN 04
  TEST_ASSERT_TRUE(s.satellitesWithSignal <= s.satellitesInView);
}

// ===========================================================================
// Bounded GNSS ready flow (pure state machine)
//
// These drive the flow exactly as diagnostics.cpp does (action -> feed) and
// cover the real-hardware scenarios: OFF -> power-on -> READY, a missed READY,
// a healthy ON engine, the ON-but-both-queries-ERROR recovery, and the bounds.
// ===========================================================================
static void test_gnss_ready_off_power_ok_then_ready_urc() {
  parsers::GnssReadyFlow flow;
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::QueryPowerState,
                        (int)flow.action());

  flow.feedPowerState(parsers::GnssPowerState::Off);
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::SendPowerOn, (int)flow.action());

  flow.feedPowerOn(parsers::GnssCmdOutcome::Accepted);
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::WaitReady, (int)flow.action());
  // "Command accepted" is recorded, but it is NOT readiness on its own.
  TEST_ASSERT_TRUE(flow.powerOnAccepted());
  TEST_ASSERT_FALSE(flow.finished());
  TEST_ASSERT_FALSE(flow.recoveryUsed());

  flow.feedReadyWait(true);
  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Ready, (int)flow.result());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::Done, (int)flow.action());
  TEST_ASSERT_TRUE(flow.readyUrcSeen());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssPowerState::Off,
                        (int)flow.initialPowerState());
}

static void test_gnss_ready_off_ready_missed_wellformed_fix_is_ready() {
  parsers::GnssReadyFlow flow;
  flow.feedPowerState(parsers::GnssPowerState::Off);
  flow.feedPowerOn(parsers::GnssCmdOutcome::Accepted);
  flow.feedReadyWait(false);  // READY URC was missed
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::ProbeFixQueries,
                        (int)flow.action());

  flow.feedProbe(parsers::GnssProbeOutcome::Answered,
                 parsers::GnssProbeOutcome::Inconclusive);
  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Ready, (int)flow.result());
  TEST_ASSERT_TRUE(flow.readyViaWellFormed());
  TEST_ASSERT_FALSE(flow.recoveryUsed());
}

// REGRESSION (proven readiness gap): an EMPTY but well-formed position answer
// proves the AT channel works -- it is NOT proof that the GNSS engine is powered
// or booted. With an unverified power state (OFF or UNREADABLE initial read) and
// a power-on command that was REJECTED (ERROR/+CME) or NOT ACCEPTED (timeout),
// a missed READY URC plus a well-formed no-fix answer must NOT be certified as
// "engine ready".
static void test_gnss_ready_unverified_power_wellformed_is_not_ready() {
  // ALL FOUR combinations of the two unverified power states and the two
  // non-accepted power-on outcomes.
  const parsers::GnssPowerState initials[2] = {parsers::GnssPowerState::Off,
                                               parsers::GnssPowerState::Unknown};
  const parsers::GnssCmdOutcome powerOns[2] = {
      parsers::GnssCmdOutcome::Rejected,
      parsers::GnssCmdOutcome::NotAccepted};
  for (int a = 0; a < 2; ++a) {
    for (int b = 0; b < 2; ++b) {
      parsers::GnssReadyFlow flow;
      flow.feedPowerState(initials[a]);
      TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::SendPowerOn,
                            (int)flow.action());
      flow.feedPowerOn(powerOns[b]);
      TEST_ASSERT_FALSE(flow.powerOnAccepted());
      TEST_ASSERT_FALSE(flow.powerConfirmedOn());
      TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::WaitReady,
                            (int)flow.action());

      flow.feedReadyWait(false);  // the READY URC was missed
      TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::ProbeFixQueries,
                            (int)flow.action());

      flow.feedProbe(parsers::GnssProbeOutcome::Answered,
                     parsers::GnssProbeOutcome::Inconclusive);
      TEST_ASSERT_TRUE(flow.finished());
      TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Unknown,
                            (int)flow.result());
      TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::GiveUp,
                            (int)flow.action());
      TEST_ASSERT_FALSE(flow.readyUrcSeen());
      TEST_ASSERT_FALSE(flow.readyViaWellFormed());
      TEST_ASSERT_FALSE(flow.recoveryUsed());  // no extra power-cycle
    }
  }
}

// The OTHER way round: the engine IS confirmed ON but reports NO FIX yet. That is
// readiness of the ENGINE -- "ready" and "position found" are NOT the same thing,
// so an empty (no-fix) well-formed answer still certifies the engine as ready.
static void test_gnss_ready_confirmed_on_without_fix_is_still_ready() {
  parsers::GnssReadyFlow flow;
  flow.feedPowerState(parsers::GnssPowerState::On);
  flow.feedReadyWait(false);
  flow.feedProbe(parsers::GnssProbeOutcome::Answered,
                 parsers::GnssProbeOutcome::Inconclusive);
  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Ready, (int)flow.result());
  TEST_ASSERT_TRUE(flow.readyViaWellFormed());
  TEST_ASSERT_FALSE(flow.recoveryUsed());
}

// REGRESSION (controlled power-cycle): once the recovery has CONFIRMED the engine
// OFF, the earlier ON evidence is STALE and must never be carried past the
// power-cycle. A re-power that is REJECTED / NOT ACCEPTED, followed by a missed
// READY URC and an empty well-formed probe, must NOT be certified as ready.
static void test_gnss_ready_stale_on_is_cleared_by_confirmed_off() {
  const parsers::GnssCmdOutcome reons[2] = {
      parsers::GnssCmdOutcome::Rejected,
      parsers::GnssCmdOutcome::NotAccepted};
  for (int i = 0; i < 2; ++i) {
    parsers::GnssReadyFlow flow;
    flow.feedPowerState(parsers::GnssPowerState::On);
    TEST_ASSERT_TRUE(flow.powerConfirmedOn());
    flow.feedReadyWait(false);
    flow.feedProbe(parsers::GnssProbeOutcome::Rejected,
                   parsers::GnssProbeOutcome::Rejected);
    TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::SendPowerOff,
                          (int)flow.action());

    flow.feedPowerOff(parsers::GnssCmdOutcome::Accepted);
    TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::ConfirmPowerOff,
                          (int)flow.action());
    flow.feedPowerState(parsers::GnssPowerState::Off);  // OFF CONFIRMED
    TEST_ASSERT_FALSE(flow.powerConfirmedOn());  // the stale ON is dropped
    TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::SendPowerOnAgain,
                          (int)flow.action());

    flow.feedPowerOn(reons[i]);
    TEST_ASSERT_FALSE(flow.powerOnAccepted());
    TEST_ASSERT_FALSE(flow.powerConfirmedOn());
    TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::WaitReadyAgain,
                          (int)flow.action());

    flow.feedReadyWait(false);  // READY URC missed again
    flow.feedProbe(parsers::GnssProbeOutcome::Answered,
                   parsers::GnssProbeOutcome::Inconclusive);
    TEST_ASSERT_TRUE(flow.finished());
    TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Unknown,
                          (int)flow.result());
    TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::GiveUp,
                          (int)flow.action());
    TEST_ASSERT_FALSE(flow.readyViaWellFormed());
    TEST_ASSERT_TRUE(flow.recoveryUsed());
  }
}

// The SUCCESSFUL re-power path stays intact: after the confirmed OFF, an ACCEPTED
// power-on restores the evidence, so a well-formed (no-fix) probe is readiness.
static void test_gnss_ready_confirmed_repower_then_probe_is_ready() {
  parsers::GnssReadyFlow flow;
  flow.feedPowerState(parsers::GnssPowerState::On);
  flow.feedReadyWait(false);
  flow.feedProbe(parsers::GnssProbeOutcome::Rejected,
                 parsers::GnssProbeOutcome::Rejected);
  flow.feedPowerOff(parsers::GnssCmdOutcome::Accepted);
  flow.feedPowerState(parsers::GnssPowerState::Off);
  flow.feedPowerOn(parsers::GnssCmdOutcome::Accepted);
  TEST_ASSERT_TRUE(flow.powerConfirmedOn());
  flow.feedReadyWait(false);
  flow.feedProbe(parsers::GnssProbeOutcome::Answered,
                 parsers::GnssProbeOutcome::Inconclusive);
  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Ready, (int)flow.result());
  TEST_ASSERT_TRUE(flow.readyViaWellFormed());
  TEST_ASSERT_TRUE(flow.recoveryUsed());
}

static void test_gnss_ready_on_working_queries_no_recovery() {
  parsers::GnssReadyFlow flow;
  flow.feedPowerState(parsers::GnssPowerState::On);
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::WaitReady, (int)flow.action());
  // Already ON: the power-on command is NOT sent at all.
  TEST_ASSERT_FALSE(flow.powerOnSent());

  flow.feedReadyWait(false);
  flow.feedProbe(parsers::GnssProbeOutcome::Answered,
                 parsers::GnssProbeOutcome::Answered);
  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Ready, (int)flow.result());
  TEST_ASSERT_FALSE(flow.recoveryUsed());
}

static void test_gnss_ready_on_both_error_single_recovery_then_ready() {
  parsers::GnssReadyFlow flow;
  flow.feedPowerState(parsers::GnssPowerState::On);
  flow.feedReadyWait(false);
  flow.feedProbe(parsers::GnssProbeOutcome::Rejected,
                 parsers::GnssProbeOutcome::Rejected);
  // Both queries ERROR on an ON engine -> ONE controlled power-cycle.
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::SendPowerOff, (int)flow.action());

  flow.feedPowerOff(parsers::GnssCmdOutcome::Accepted);
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::ConfirmPowerOff,
                        (int)flow.action());
  flow.feedPowerState(parsers::GnssPowerState::Off);
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::SendPowerOnAgain,
                        (int)flow.action());
  flow.feedPowerOn(parsers::GnssCmdOutcome::Accepted);
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::WaitReadyAgain,
                        (int)flow.action());

  flow.feedReadyWait(true);
  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Ready, (int)flow.result());
  TEST_ASSERT_TRUE(flow.recoveryUsed());
}

static void test_gnss_ready_after_recovery_still_error_is_unknown() {
  parsers::GnssReadyFlow flow;
  flow.feedPowerState(parsers::GnssPowerState::On);
  flow.feedReadyWait(false);
  flow.feedProbe(parsers::GnssProbeOutcome::Rejected,
                 parsers::GnssProbeOutcome::Rejected);
  flow.feedPowerOff(parsers::GnssCmdOutcome::Accepted);
  flow.feedPowerState(parsers::GnssPowerState::Off);
  flow.feedPowerOn(parsers::GnssCmdOutcome::Accepted);
  flow.feedReadyWait(false);  // READY missed after recovery too
  flow.feedProbe(parsers::GnssProbeOutcome::Rejected,
                 parsers::GnssProbeOutcome::Rejected);

  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Unknown, (int)flow.result());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::GiveUp, (int)flow.action());
  TEST_ASSERT_TRUE(flow.recoveryUsed());
}

static void test_gnss_ready_recovery_runs_at_most_once() {
  parsers::GnssReadyFlow flow;
  flow.feedPowerState(parsers::GnssPowerState::On);
  flow.feedReadyWait(false);
  flow.feedProbe(parsers::GnssProbeOutcome::Rejected,
                 parsers::GnssProbeOutcome::Rejected);
  flow.feedPowerOff(parsers::GnssCmdOutcome::Accepted);
  flow.feedPowerState(parsers::GnssPowerState::Off);
  flow.feedPowerOn(parsers::GnssCmdOutcome::Accepted);
  flow.feedReadyWait(false);
  flow.feedProbe(parsers::GnssProbeOutcome::Rejected,
                 parsers::GnssProbeOutcome::Rejected);
  // No SECOND power-cycle is ever offered.
  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_TRUE(flow.action() != parsers::GnssReadyAction::SendPowerOff);
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Unknown, (int)flow.result());
}

static void test_gnss_ready_probe_rounds_are_bounded() {
  parsers::GnssReadyPlan plan;
  plan.maxProbeRounds = 2;
  plan.allowRecovery = false;
  parsers::GnssReadyFlow flow(plan);
  flow.feedPowerState(parsers::GnssPowerState::On);
  flow.feedReadyWait(false);

  flow.feedProbe(parsers::GnssProbeOutcome::Inconclusive,
                 parsers::GnssProbeOutcome::Inconclusive);
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::ProbeFixQueries,
                        (int)flow.action());
  flow.feedProbe(parsers::GnssProbeOutcome::Inconclusive,
                 parsers::GnssProbeOutcome::Inconclusive);
  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_EQUAL_INT(2, (int)flow.probeRounds());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Unknown, (int)flow.result());
}

static void test_gnss_ready_off_confirm_is_bounded() {
  parsers::GnssReadyPlan plan;
  plan.maxOffConfirmAttempts = 2;
  parsers::GnssReadyFlow flow(plan);
  flow.feedPowerState(parsers::GnssPowerState::On);
  flow.feedReadyWait(false);
  flow.feedProbe(parsers::GnssProbeOutcome::Rejected,
                 parsers::GnssProbeOutcome::Rejected);
  flow.feedPowerOff(parsers::GnssCmdOutcome::Accepted);

  // OFF is never observed: the confirm re-query is capped, then it gives up.
  flow.feedPowerState(parsers::GnssPowerState::On);
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyAction::ConfirmPowerOff,
                        (int)flow.action());
  flow.feedPowerState(parsers::GnssPowerState::On);
  TEST_ASSERT_TRUE(flow.finished());
  TEST_ASSERT_EQUAL_INT(2, (int)flow.offConfirmAttempts());
  TEST_ASSERT_EQUAL_INT((int)parsers::GnssReadyResult::Unknown, (int)flow.result());
}

// ===========================================================================
// GNSS summary text helpers
// ===========================================================================
static void test_gnss_initial_power_state_text_states_off_plainly() {
  const std::string off =
      parsers::gnssInitialPowerStateText(parsers::GnssPowerState::Off);
  TEST_ASSERT_TRUE(off.find("OFF") != std::string::npos);
  // A normal OFF start must NOT be mislabelled "not understood".
  TEST_ASSERT_TRUE(off.find("not understood") == std::string::npos);

  const std::string on =
      parsers::gnssInitialPowerStateText(parsers::GnssPowerState::On);
  TEST_ASSERT_TRUE(on.find("ON") != std::string::npos);

  const std::string unknown =
      parsers::gnssInitialPowerStateText(parsers::GnssPowerState::Unknown);
  TEST_ASSERT_TRUE(unknown.find("not understood") != std::string::npos);
}

static void test_gnss_nmea_fix_reason_never_claims_sentences_when_none_seen() {
  const std::string none = parsers::gnssNmeaFixReason(false, false);
  TEST_ASSERT_TRUE(none.find("sentences seen") == std::string::npos);
  TEST_ASSERT_TRUE(none.find("not measured") != std::string::npos);

  const std::string seenNoFix = parsers::gnssNmeaFixReason(true, false);
  TEST_ASSERT_TRUE(seenNoFix.find("sentences seen but no position fix") !=
                   std::string::npos);

  TEST_ASSERT_TRUE(parsers::gnssNmeaFixReason(true, true).empty());
}

static void test_gnss_ready_reason_text_distinguishes_the_two_paths() {
  TEST_ASSERT_TRUE(parsers::gnssReadyReasonText(parsers::GnssReadyReason::ReadyUrc)
                       .find("READY") != std::string::npos);
  TEST_ASSERT_TRUE(
      parsers::gnssReadyReasonText(parsers::GnssReadyReason::WellFormedFix)
          .find("well-formed") != std::string::npos);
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
  RUN_TEST(test_nmea_gsv_counts_unique_in_view_satellites);
  RUN_TEST(test_nmea_rmc_active_is_fix_and_void_is_not);
  RUN_TEST(test_nmea_ignores_non_nmea_and_unknown_sentence_types);
  RUN_TEST(test_nmea_over_long_satellite_field_is_not_wrapped);
  RUN_TEST(test_nmea_multiline_combines_gga_gsv_rmc);
  RUN_TEST(test_nmea_gga_hdop_and_time_are_recorded);
  RUN_TEST(test_nmea_gga_empty_hdop_is_not_a_value);
  RUN_TEST(test_nmea_gsa_parses_fixtype_and_dop);
  RUN_TEST(test_nmea_gsa_reads_the_optional_system_id);
  RUN_TEST(test_nmea_gsa_systems_are_kept_separate_and_never_averaged);
  RUN_TEST(test_nmea_gsa_empty_and_invalid_fields_leave_flags_false);
  RUN_TEST(test_nmea_correct_checksum_is_accepted);
  RUN_TEST(test_nmea_bad_checksum_rejects_the_sentence);
  RUN_TEST(test_nmea_absent_checksum_is_still_processed);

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

  RUN_TEST(test_switch_value_on_off_and_unknown);
  RUN_TEST(test_urc_int_parses_first_field_and_flags_bad_values);
  RUN_TEST(test_urc_text_parses_payload_and_strips_quotes);
  RUN_TEST(test_gsv_signal_strength_is_measured);
  RUN_TEST(test_gsv_all_zero_signal_reports_no_signal_data);
  RUN_TEST(test_gsv_per_constellation_counts);

  RUN_TEST(test_switch_value_real_hardware_cvauxs_is_on);
  RUN_TEST(test_urc_int_real_hardware_values);
  RUN_TEST(test_urc_text_real_hardware_cgnssnmea_list);
  RUN_TEST(test_resolve_keeps_measured_pass_despite_later_desync);
  RUN_TEST(test_resolve_skips_only_checks_never_reached);

  RUN_TEST(test_gsv_repeated_cycle_does_not_double_count);
  RUN_TEST(test_gsv_higher_cn0_updates_the_same_satellite);
  RUN_TEST(test_gsv_same_prn_in_different_constellations_is_separate);
  RUN_TEST(test_gsv_empty_or_zero_cn0_is_not_a_signal);
  RUN_TEST(test_gsv_multi_sentence_repeated_unique_count_and_stats);
  RUN_TEST(test_gsv_signal_count_never_exceeds_satellites_in_view);

  RUN_TEST(test_gnss_ready_off_power_ok_then_ready_urc);
  RUN_TEST(test_gnss_ready_off_ready_missed_wellformed_fix_is_ready);
  RUN_TEST(test_gnss_ready_unverified_power_wellformed_is_not_ready);
  RUN_TEST(test_gnss_ready_confirmed_on_without_fix_is_still_ready);
  RUN_TEST(test_gnss_ready_stale_on_is_cleared_by_confirmed_off);
  RUN_TEST(test_gnss_ready_confirmed_repower_then_probe_is_ready);
  RUN_TEST(test_gnss_ready_on_working_queries_no_recovery);
  RUN_TEST(test_gnss_ready_on_both_error_single_recovery_then_ready);
  RUN_TEST(test_gnss_ready_after_recovery_still_error_is_unknown);
  RUN_TEST(test_gnss_ready_recovery_runs_at_most_once);
  RUN_TEST(test_gnss_ready_probe_rounds_are_bounded);
  RUN_TEST(test_gnss_ready_off_confirm_is_bounded);
  RUN_TEST(test_gnss_initial_power_state_text_states_off_plainly);
  RUN_TEST(test_gnss_nmea_fix_reason_never_claims_sentences_when_none_seen);
  RUN_TEST(test_gnss_ready_reason_text_distinguishes_the_two_paths);

  RUN_TEST(test_gnss_latitude_five_and_six_digit_fractions_are_valid);
  RUN_TEST(test_gnss_longitude_five_and_six_digit_fractions_are_valid);
  RUN_TEST(test_gnss_seven_digit_fraction_is_rejected);
  RUN_TEST(test_gnss_six_digit_boundary_minutes_must_still_be_zero);
  RUN_TEST(test_gnss_valid_fix_does_not_leak_the_coordinate);
  RUN_TEST(test_gnss_rejection_reason_never_contains_the_coordinate);
  RUN_TEST(test_cgnssinfo_finds_five_and_six_digit_precision_quartet);
  RUN_TEST(test_cgnssinfo_reason_never_contains_the_coordinate);
  RUN_TEST(test_cgnssinfo_standard_layout_quality_is_parsed);
  RUN_TEST(test_cgnssinfo_foreign_galileo_layout_quality_is_parsed);
  RUN_TEST(test_cgnssinfo_domestic_layout_uses_valid_svs);
  RUN_TEST(test_cgnssinfo_layouts_are_not_cross_accepted);
  RUN_TEST(test_cgnssinfo_quality_gate_accepts_and_rejects);
  RUN_TEST(test_cgnssinfo_foreign_layout_with_empty_count_is_parsed);
  RUN_TEST(test_cgnssinfo_empty_count_gate_accepts_good_and_rejects_bad);
  RUN_TEST(test_cgnssinfo_empty_or_broken_counts_are_rejected);
  RUN_TEST(test_cgnssinfo_full_at_response_with_echo_is_parsed);
  RUN_TEST(test_cgnssinfo_terminal_error_response_is_absent);
  RUN_TEST(test_cgnssinfo_diag_names_the_failing_stage);
  RUN_TEST(test_cgnssinfo_dop_rejection_diag_separates_field_status);
  RUN_TEST(test_cgnssinfo_quartet_subreason_is_reported);
  RUN_TEST(test_cgnssinfo_decimal_degrees_are_parsed);
  RUN_TEST(test_cgnssinfo_decimal_degrees_signs_and_bounds);
  RUN_TEST(test_cgnssinfo_mixed_coordinate_forms_are_rejected);
  RUN_TEST(test_cgnssinfo_broken_decimal_degrees_are_rejected);
  RUN_TEST(test_cgnssinfo_keeps_the_matched_position_when_asked);
  RUN_TEST(test_cgnssinfo_default_call_retains_no_position);
  RUN_TEST(test_cgnssinfo_keeps_the_decimal_form_position);
  RUN_TEST(test_cgnssinfo_no_position_is_retained_without_a_known_layout);
  RUN_TEST(test_cgnssinfo_keepfix_changes_nothing_else);
  RUN_TEST(test_nmea_gsv_counts_unique_in_view_satellites);
  RUN_TEST(test_nmea_in_view_total_sums_across_constellations);
  RUN_TEST(test_nmea_gb_and_bd_share_one_beidou_key);
  RUN_TEST(test_nmea_repeated_gsv_cycle_does_not_inflate_in_view);
  RUN_TEST(test_nmea_signal_less_prn_is_in_view_but_not_with_signal);
  RUN_TEST(test_nmea_with_signal_never_exceeds_in_view);

  return UNITY_END();
}
