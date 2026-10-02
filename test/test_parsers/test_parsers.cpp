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

  RUN_TEST(test_registration_home_network_is_registered);
  RUN_TEST(test_registration_roaming_counts_as_registered);
  RUN_TEST(test_registration_eps_fields_are_parsed_individually);
  RUN_TEST(test_registration_searching_is_not_registered);
  RUN_TEST(test_registration_denied_is_not_registered);
  RUN_TEST(test_registration_non_numeric_status_is_not_parsed);
  RUN_TEST(test_registration_out_of_range_status_is_not_parsed);
  RUN_TEST(test_registration_missing_token_reports_absence);
  RUN_TEST(test_registration_single_field_is_rejected);

  RUN_TEST(test_csq_valid_rssi_maps_to_dbm);
  RUN_TEST(test_csq_99_means_unknown_not_disconnected);
  RUN_TEST(test_csq_absent_is_not_present);
  RUN_TEST(test_csq_non_numeric_is_not_parsed);
  RUN_TEST(test_csq_out_of_range_is_not_parsed);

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

  return UNITY_END();
}
