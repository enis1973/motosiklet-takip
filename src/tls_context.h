#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "at_client.h"

// ---------------------------------------------------------------------------
// Certificate-verified HTTPS provisioning (Arduino-free, host-testable).
//
// Goal: configure a SEPARATE A76XX TLS context (default id 1) so the module
// VERIFIES the server certificate (CA chain) instead of trusting anything.
// The earlier observation was +HTTPACTION 715 (TLS handshake failure) while the
// default context 0 used authmode=0 (no verification), no CA, SNI off and
// ignorelocaltime=1 -- all insecure defaults.
//
// This module WRITES only what is required for the test and nothing else:
//   * reads the modem clock (AT+CCLK?); it sets the clock ONLY from a trusted
//     UTC epoch supplied by the caller -- it NEVER embeds a fixed date;
//   * lists the stored certificates (AT+CCERTLIST) and downloads the CA ONLY
//     when it is ABSENT, with AT+CCERTDOWN (prompt '>' then exactly <len>
//     bytes). It never deletes or overwrites an existing certificate file, so
//     repeated runs are safe and idempotent;
//   * configures ONLY context 1 (AT+CSSLCFG="...",1,...) with TLS1.2,
//     authmode=1 (server/root CA), enableSNI=1, ignorelocaltime=0 and the CA;
//   * re-reads the context and the certificate list to CONFIRM the settings.
//
// It NEVER sends an HTTPS request (that is a separate, bounded stage) and it
// NEVER touches TLS context 0, the APN/PDP contexts, the IMEI or the GNSS
// settings. Every exchange is bounded; after a lost-sync latch NOTHING is sent.
//
// HONESTY: SNI being enabled is NOT proof that the hostname was verified. The
// CA chain and the hostname check are separate statements and are always
// reported separately (see the caller).
// ---------------------------------------------------------------------------

namespace tlsctx {

// Format a UTC epoch (seconds since 1970-01-01) as the A76XX clock string
// "yy/MM/dd,hh:mm:ss+00". Returns false when epochUtc == 0 (unknown) or the
// resulting year is outside 2000..2099. Pure: no clock is read or written.
bool formatCclk(uint32_t epochUtc, std::string& out);

// True when a modem clock string "yy/MM/dd,hh:mm:ss+zz" can be TRUSTED for
// certificate-time checks: well-formed AND within plausible ranges
// (year 2024..2069, month 1..12, day 1..31, hh<24, mm<60, ss<60). The SIMCom
// power-on defaults (year 70/80, 00:00:00) are therefore rejected.
bool clockUsable(const std::string& clock);

// Converts a modem clock string "yy/MM/dd,hh:mm:ss+00" to a Unix epoch (UTC).
// Only the "+00" zone is converted, because the A76XX "zz" zone follows the GSM
// quarter-hour convention, which is ambiguous; anything non-UTC returns false.
// Pure: no clock is read or written.
bool cclkToEpoch(const std::string& clock, uint32_t& outEpoch);

// READ-ONLY: sends AT+CCLK? and reports the clock string plus whether it is
// usable (clockUsable). Never writes anything. `desynced` is set when the AT
// channel was lost. Returns false when the query itself did not complete.
bool readModemClock(AtClient& at,
                    uint32_t timeoutMs,
                    uint8_t retries,
                    std::string& clockOut,
                    bool& usable,
                    bool& desynced);

struct Plan {
  int contextId = 1;                        // the SEPARATE test context
  std::string caFileName = "isrgrootx2.pem";// a NEW file; existing certs untouched
  const char* caPem = nullptr;              // the CA PEM bytes to download
  size_t caPemLen = 0;                      // EXACT byte length for AT+CCERTDOWN

  // Trusted UTC (seconds since 1970) supplied by the caller from a real source
  // (NTP/GNSS). 0 = none: a usable modem clock is then REQUIRED, otherwise the
  // flow stops WITHOUT writing anything and WITHOUT starting the HTTPS test.
  uint32_t trustedEpochUtc = 0;

  uint32_t handshakeTimeoutMs = 2000;
  uint8_t handshakeTries = 5;
  uint32_t commandTimeoutMs = 5000;
  uint32_t promptTimeoutMs = 10000;   // bounded wait for the AT+CCERTDOWN '>'
  uint32_t certDownTimeoutMs = 120000;// documented A76XX CCERTDOWN max response
  uint8_t retries = 1;                // ADDITIONAL attempts per plain command
};

struct Result {
  bool ran = false;
  bool handshakeOk = false;
  bool desynced = false;
  int contextId = -1;  // the REAL context this provisioning targeted (from Plan)

  // Clock
  bool clockRead = false;
  bool clockParsed = false;
  std::string clockBefore;         // as read
  bool clockWasUsable = false;     // a real modulus clock was already trusted
  bool clockWritten = false;       // AT+CCLK was sent from trustedEpochUtc
  bool clockWriteOk = false;
  std::string clockAfter;          // after the (optional) write
  bool clockAfterUsable = false;
  bool clockVerifiedClose = false; // re-read clock is CLOSE to the trusted UTC

  // CA upload
  bool caAlreadyPresent = false;   // the CA file already existed -> NOT re-downloaded
  bool caUploadStarted = false;
  bool caUploaded = false;
  size_t caUploadLen = 0;

  // Context configuration + verification
  bool contextConfigured = false;  // all five context-1 writes returned OK
  bool contextVerified = false;    // the re-read matched the intent
  int sslversion = -1;
  int authmode = -1;
  int ignorelocaltime = -1;
  std::string caFile;              // CA file name reported for context 1
  bool caAssigned = false;
  int enableSni = -1;

  bool caFileListed = false;       // AT+CCERTLIST shows the CA file
  size_t certCount = 0;

  // True when NO usable clock could be established: the caller MUST NOT start
  // any HTTPS request in that case (certificate-time checking would fail).
  bool needsTrustedTime = false;

  std::string reason;
};

// Progress callback: one short, URL-free stage name per step. May be nullptr.
using StageFn = void (*)(void* ctx, const char* stage);

void runProvision(AtClient& at, const Plan& plan, Result& out,
                  StageFn onStage = nullptr, void* ctx = nullptr);

}  // namespace tlsctx
