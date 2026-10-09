#include "tls_context.h"

#include <cstdio>
#include <ctime>

#include "parsers.h"

// ---------------------------------------------------------------------------
// Implementation notes (see the rules in tls_context.h):
//   * commands are the documented A76XX ones, verified in the official
//     A76XX AT Command Manual V1.09 (chapter 19):
//       AT+CSSLCFG=<idx>                         read one context
//       AT+CSSLCFG="<item>",<idx>,<value>        configure the context
//       AT+CCERTDOWN=<filename>,<len>            '>' prompt, then <len> bytes
//       AT+CCLK? / AT+CCLK=<time>                modem clock
//   * the CA file gets a NEW name; nothing is deleted (no AT+CCERTDELE) and
//     context 0 is never touched;
//   * a lost-sync latch (desync) stops the flow at once -- nothing is sent
//     afterwards (AtClient refuses it anyway);
//   * an unusable clock with no trusted UTC supplied aborts BEFORE any write and
//     BEFORE any HTTPS request.
// ---------------------------------------------------------------------------

namespace tlsctx {

namespace {

void reportStage(StageFn fn, void* ctx, const char* name) {
  if (fn != nullptr) {
    fn(ctx, name);
  }
}

// Bounded AT handshake (fixed commands only), shared with the HTTPS stage.
bool handshake(AtClient& at, const Plan& plan, StageFn onStage, void* ctx,
               bool& desynced, std::string& reason) {
  reportStage(onStage, ctx, "AT handshake");
  std::string response;
  bool ok = false;
  for (uint8_t attempt = 0; attempt < plan.handshakeTries; ++attempt) {
    if (at.send("AT", response, plan.handshakeTimeoutMs, 0)) {
      ok = true;
      break;
    }
    if (at.desynchronized()) {
      break;  // a timeout is a lost-sync condition: do NOT send another "AT"
    }
  }
  if (!ok) {
    desynced = at.desynchronized();
    reason = desynced ? "no AT reply; the channel is desynchronised"
                      : "no AT reply from the modem";
    return false;
  }
  std::string echo;
  (void)at.send("ATE0", echo, plan.handshakeTimeoutMs, 1);
  return true;
}

bool digitAt(const std::string& s, size_t p) {
  return p < s.size() && s[p] >= '0' && s[p] <= '9';
}

int twoDigits(const std::string& s, size_t p) {
  return (s[p] - '0') * 10 + (s[p + 1] - '0');
}

bool leapYear(int y) {
  return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

int daysInMonth(int y, int m) {
  static const int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m < 1 || m > 12) {
    return 0;
  }
  if (m == 2) {
    return leapYear(y) ? 29 : 28;
  }
  return kDays[m - 1];
}

int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= (m <= 2u);
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153u * (m + (m > 2u ? -3u : 9u)) + 2u) / 5u + d - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

// The re-read modem clock must be within this many seconds of the trusted UTC we
// wrote; a larger gap means the write did not take effect as intended.
constexpr uint32_t kClockToleranceSec = 900;  // 15 minutes

}  // namespace

bool formatCclk(uint32_t epochUtc, std::string& out) {
  out.clear();
  if (epochUtc == 0) {
    return false;  // unknown time must never be turned into a fixed date
  }
  const std::time_t t = static_cast<std::time_t>(epochUtc);
  const std::tm* r = std::gmtime(&t);  // UTC
  if (r == nullptr) {
    return false;
  }
  const std::tm tmv = *r;
  const int year = tmv.tm_year + 1900;
  if (year < 2000 || year > 2099) {
    return false;
  }
  char buf[40];
  const int n = std::snprintf(buf, sizeof(buf), "%02d/%02d/%02d,%02d:%02d:%02d+00",
                              year % 100, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
                              tmv.tm_min, tmv.tm_sec);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) {
    return false;
  }
  out.assign(buf);
  return true;
}

bool clockUsable(const std::string& c) {
  if (c.size() < 20) {
    return false;
  }
  for (size_t p : {0u, 1u, 3u, 4u, 6u, 7u, 9u, 10u, 12u, 13u, 15u, 16u, 18u,
                   19u}) {
    if (!digitAt(c, p)) {
      return false;
    }
  }
  if (c[2] != '/' || c[5] != '/' || c[8] != ',' || c[11] != ':' ||
      c[14] != ':' || (c[17] != '+' && c[17] != '-')) {
    return false;
  }
  const int yy = twoDigits(c, 0);
  const int mm = twoDigits(c, 3);
  const int dd = twoDigits(c, 6);
  const int hh = twoDigits(c, 9);
  const int mi = twoDigits(c, 12);
  const int ss = twoDigits(c, 15);
  if (yy < 24 || yy > 69) {
    // Accept only 2024..2069. The SIMCom power-on defaults (year 70 / 80 / 00)
    // and any implausible far-future value are rejected.
    return false;
  }
  if (mm < 1 || mm > 12 || dd < 1 || dd > 31) {
    return false;
  }
  if (hh > 23 || mi > 59 || ss > 59) {
    return false;
  }
  return true;
}

bool cclkToEpoch(const std::string& clock, uint32_t& outEpoch) {
  outEpoch = 0;
  const std::string& c = clock;
  if (c.size() < 20) {
    return false;
  }
  // Only the UTC zone (+00) is converted (see the header).
  if (c[2] != '/' || c[5] != '/' || c[8] != ',' || c[11] != ':' ||
      c[14] != ':' || c[17] != '+' || c[18] != '0' || c[19] != '0') {
    return false;
  }
  for (size_t p : {0u, 1u, 3u, 4u, 6u, 7u, 9u, 10u, 12u, 13u, 15u, 16u}) {
    if (!digitAt(c, p)) {
      return false;
    }
  }
  const int yy = twoDigits(c, 0);
  const int mm = twoDigits(c, 3);
  const int dd = twoDigits(c, 6);
  const int hh = twoDigits(c, 9);
  const int mi = twoDigits(c, 12);
  const int ss = twoDigits(c, 15);
  if (yy < 24 || yy > 69) {
    return false;
  }
  const int year = 2000 + yy;
  if (mm < 1 || mm > 12 || dd < 1 || dd > daysInMonth(year, mm)) {
    return false;
  }
  if (hh > 23 || mi > 59 || ss > 59) {
    return false;
  }
  const int64_t days =
      daysFromCivil(year, static_cast<unsigned>(mm), static_cast<unsigned>(dd));
  const int64_t epoch = days * 86400 + hh * 3600 + mi * 60 + ss;
  if (epoch < 0 || epoch > 0xFFFFFFFFLL) {
    return false;
  }
  outEpoch = static_cast<uint32_t>(epoch);
  return true;
}

bool readModemClock(AtClient& at, uint32_t timeoutMs, uint8_t retries,
                    std::string& clockOut, bool& usable, bool& desynced) {
  clockOut.clear();
  usable = false;
  desynced = false;
  std::string response;
  const bool ok = at.send("AT+CCLK?", response, timeoutMs, retries);
  if (at.desynchronized()) {
    desynced = true;
    return false;
  }
  if (!ok) {
    return false;
  }
  parsers::ModemClock clk;
  if (parsers::parseCclk(response, clk) && clk.parsed) {
    clockOut = clk.clock;
    usable = clockUsable(clk.clock);
  }
  return true;
}

void runProvision(AtClient& at, const Plan& plan, Result& out, StageFn onStage,
                  void* ctx) {
  out = Result();
  out.ran = true;
  out.contextId = plan.contextId;  // the REAL context every stage/reason refers to
  const std::string ctxId = std::to_string(plan.contextId);

  const auto abortIfDesync = [&](const char* stage) -> bool {
    if (at.desynchronized()) {
      out.desynced = true;
      out.reason = std::string("channel desynchronised during ") + stage;
      return true;
    }
    return false;
  };

  // --- 1) Bounded AT handshake ---------------------------------------------
  {
    bool hsDesync = false;
    std::string hsReason;
    if (!handshake(at, plan, onStage, ctx, hsDesync, hsReason)) {
      out.desynced = hsDesync;
      out.reason = hsReason;
      return;
    }
    out.handshakeOk = true;
  }
  if (abortIfDesync("the AT handshake")) {
    return;
  }

  // --- 2) Read the modem clock (READ-ONLY) ---------------------------------
  reportStage(onStage, ctx, "read AT+CCLK?");
  {
    std::string response;
    if (at.send("AT+CCLK?", response, plan.commandTimeoutMs, plan.retries)) {
      out.clockRead = true;
      parsers::ModemClock clk;
      if (parsers::parseCclk(response, clk)) {
        out.clockParsed = clk.parsed;
        out.clockBefore = clk.clock;
        out.clockWasUsable = clk.parsed && clockUsable(clk.clock);
      }
    }
  }
  if (abortIfDesync("the clock query")) {
    return;
  }

  if (!out.clockWasUsable) {
    // Without a usable clock the certificate time check (ignorelocaltime=0)
    // cannot pass. Do NOT start the HTTPS test. Prefer a trusted UTC epoch from
    // a real source (NTP/GNSS) supplied by the caller; never a fixed date.
    if (plan.trustedEpochUtc == 0) {
      out.needsTrustedTime = true;
      out.reason =
          "the modem clock is not usable and no trusted UTC was supplied; "
          "certificate-time checking (ignorelocaltime=0) needs a correct clock, "
          "so NO HTTPS request was sent. Provide a trusted UTC (NTP/GNSS).";
      return;  // nothing written, no HTTPS
    }

    std::string clkStr;
    if (!formatCclk(plan.trustedEpochUtc, clkStr)) {
      out.needsTrustedTime = true;
      out.reason = "the supplied trusted UTC epoch could not be formatted";
      return;
    }
    reportStage(onStage, ctx, "write AT+CCLK (trusted UTC)");
    {
      const std::string command = std::string("AT+CCLK=\"") + clkStr + "\"";
      std::string response;
      out.clockWritten = true;
      out.clockWriteOk =
          at.send(command.c_str(), response, plan.commandTimeoutMs, plan.retries);
    }
    if (abortIfDesync("the clock write")) {
      return;
    }
    reportStage(onStage, ctx, "re-read AT+CCLK?");
    {
      std::string response;
      if (at.send("AT+CCLK?", response, plan.commandTimeoutMs, plan.retries)) {
        parsers::ModemClock clk;
        if (parsers::parseCclk(response, clk)) {
          out.clockAfter = clk.clock;
          out.clockAfterUsable = clk.parsed && clockUsable(clk.clock);
        }
      }
    }
    if (abortIfDesync("the clock re-read")) {
      return;
    }
    if (out.clockAfterUsable) {
      uint32_t afterEpoch = 0;
      if (cclkToEpoch(out.clockAfter, afterEpoch)) {
        const uint32_t diff = afterEpoch > plan.trustedEpochUtc
                                  ? afterEpoch - plan.trustedEpochUtc
                                  : plan.trustedEpochUtc - afterEpoch;
        out.clockVerifiedClose = diff <= kClockToleranceSec;
      }
    }
    if (!out.clockWriteOk || !out.clockAfterUsable || !out.clockVerifiedClose) {
      out.needsTrustedTime = true;
      out.reason =
          "could not establish a modem clock that is USABLE and CLOSE to the "
          "trusted UTC; NO HTTPS request was sent";
      return;
    }
  } else {
    out.clockAfter = out.clockBefore;
    out.clockAfterUsable = true;
  }

  // --- 3) Download the CA file (NEW name; existing certs untouched) --------
  if (plan.caPem == nullptr || plan.caPemLen == 0) {
    out.reason = "no CA material was supplied";
    return;
  }
  // List the stored certificates FIRST. When the CA file already exists the
  // download is SKIPPED (repeated runs stay safe and idempotent, and no other
  // certificate is ever deleted or overwritten).
  reportStage(onStage, ctx, "AT+CCERTLIST (check for the CA file)");
  {
    std::string response;
    if (at.send("AT+CCERTLIST", response, plan.commandTimeoutMs, plan.retries)) {
      parsers::CertList list;
      if (parsers::parseCertList(response, list)) {
        for (size_t i = 0; i < list.files.size(); ++i) {
          if (list.files[i] == plan.caFileName) {
            out.caAlreadyPresent = true;
          }
        }
      }
    }
  }
  if (abortIfDesync("the certificate list")) {
    return;
  }

  if (out.caAlreadyPresent) {
    out.caUploadLen = plan.caPemLen;
    out.caUploaded = true;  // already on the module; nothing was written
  } else {
    reportStage(onStage, ctx, "AT+CCERTDOWN (CA upload)");
    const std::string command = std::string("AT+CCERTDOWN=\"") + plan.caFileName +
                                "\"," + std::to_string(plan.caPemLen);
    std::string response;
    out.caUploadStarted = true;
    out.caUploadLen = plan.caPemLen;
    out.caUploaded = at.sendDataAfterPrompt(
        command.c_str(), reinterpret_cast<const uint8_t*>(plan.caPem),
        plan.caPemLen, response, plan.promptTimeoutMs, plan.certDownTimeoutMs);
    if (abortIfDesync("the CA download")) {
      return;
    }
    if (!out.caUploaded) {
      out.reason = "AT+CCERTDOWN did not end in a terminal OK";
      return;
    }
  }

  // --- 4) Configure ONLY the target context (TLS1.2, authmode=1, SNI, time) --
  reportStage(onStage, ctx, ("configure TLS context " + ctxId).c_str());
  {
    const std::string idx = std::to_string(plan.contextId);
    const auto writeItem = [&](const char* item, const std::string& value) -> bool {
      const std::string command = std::string("AT+CSSLCFG=\"") + item + "\"," + idx +
                                  "," + value;
      std::string response;
      return at.send(command.c_str(), response, plan.commandTimeoutMs, plan.retries);
    };

    bool ok = true;
    // Order: version/auth/SNI/time, then the CA file name last so the context is
    // fully specified before it points at the downloaded certificate.
    ok = writeItem("sslversion", "3") && ok;      // 3 = TLS1.2 only
    ok = writeItem("authmode", "1") && ok;        // 1 = server auth (root CA)
    ok = writeItem("enableSNI", "1") && ok;       // SNI on
    ok = writeItem("ignorelocaltime", "0") && ok; // enforce the time check
    ok = writeItem("cacert", std::string("\"") + plan.caFileName + "\"") && ok;
    out.contextConfigured = ok;
  }
  if (abortIfDesync("the context configuration")) {
    return;
  }
  if (!out.contextConfigured) {
    out.reason = "a TLS context " + ctxId +
                 " write was rejected (context left unchanged)";
    return;
  }

  // --- 5) Verify: re-read the context and list the certificate files --------
  reportStage(onStage, ctx, ("verify AT+CSSLCFG=" + ctxId).c_str());
  {
    std::string response;
    const std::string command = std::string("AT+CSSLCFG=") + std::to_string(plan.contextId);
    if (at.send(command.c_str(), response, plan.commandTimeoutMs, plan.retries)) {
      parsers::CsslcfgContext c;
      if (parsers::parseCsslcfg(response, c) && c.parsed) {
        out.sslversion = c.sslversion;
        out.authmode = c.authmode;
        out.ignorelocaltime = c.ignorelocaltime;
        out.caFile = c.caFile;
        out.caAssigned = c.caAssigned();
        out.enableSni = c.enableSni;
        out.contextVerified = (c.sslversion == 3 && c.authmode == 1 &&
                               c.ignorelocaltime == 0 && c.enableSni == 1 &&
                               c.caAssigned() && c.caFile == plan.caFileName);
      }
    }
  }
  if (abortIfDesync("the context verification")) {
    return;
  }

  reportStage(onStage, ctx, "verify AT+CCERTLIST");
  {
    std::string response;
    if (at.send("AT+CCERTLIST", response, plan.commandTimeoutMs, plan.retries)) {
      parsers::CertList list;
      if (parsers::parseCertList(response, list)) {
        out.certCount = list.files.size();
        for (size_t i = 0; i < list.files.size(); ++i) {
          if (list.files[i] == plan.caFileName) {
            out.caFileListed = true;
          }
        }
      }
    }
  }
  if (abortIfDesync("the certificate list")) {
    return;
  }

  if (!out.contextVerified) {
    out.reason =
        "context " + ctxId + " was written but the re-read did not confirm it";
  } else if (!out.caFileListed) {
    out.reason =
        "context " + ctxId +
        " verified, but the CA file was not listed by AT+CCERTLIST (the file may "
        "not have been stored)";
  } else if (out.caAlreadyPresent) {
    out.reason =
        "TLS context " + ctxId +
        " provisioned and verified (existing CA file REUSED, not re-downloaded): "
        "TLS1.2, authmode=1 (server CA), SNI on, ignorelocaltime=0, CA assigned";
  } else {
    out.reason =
        "TLS context " + ctxId +
        " provisioned and verified (CA file downloaded): TLS1.2, authmode=1 "
        "(server CA), SNI on, ignorelocaltime=0, CA assigned";
  }
}

}  // namespace tlsctx
