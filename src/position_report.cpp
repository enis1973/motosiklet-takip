#include "position_report.h"

#include <cstdio>

#include "https_test.h"
#include "parsers.h"

// ---------------------------------------------------------------------------
// Implementation notes (see the rules in position_report.h):
//   * the transport is the SAME bounded httpstest::run used by the HTTPS test
//     (HTTPINIT -> HTTPPARA SSLCFG -> HTTPPARA URL -> HTTPACTION -> bounded URC
//     -> HTTPTERM on every non-desync path). After a desync latch NOTHING more
//     is transmitted;
//   * the ingest URL is built by a PURE function and validated BEFORE any HTTP
//     command is sent; an invalid/stale/default fix means NOTHING is sent;
//   * the URL (which carries the coordinates) is NEVER logged by this module.
// ---------------------------------------------------------------------------

namespace posreport {

namespace {

void reportStage(StageFn fn, void* ctx, const char* name) {
  if (fn != nullptr) {
    fn(ctx, name);
  }
}

// A finite coordinate/measurement: NaN fails `v == v`; +/- infinity fails the
// magnitude bound. Coordinates are small in practice, so +/-1e9 is a safe cap.
bool finiteValue(double v) {
  return (v == v) && (v >= -1.0e9) && (v <= 1.0e9);
}

// URL-encode an identifier: keep [A-Za-z0-9._-] literally, percent-encode the
// rest (uppercase hex). The uniqueId is a short ASCII token, never the IMEI.
std::string urlEncodeId(const std::string& in) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(in[i]);
    const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    if (safe) {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0x0F]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

std::string fmtFixed(double v, int decimals) {
  char buf[40];
  const int n = std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
  if (n <= 0) {
    return std::string("0");
  }
  return std::string(buf);
}

}  // namespace

bool buildIngestUrl(const Options& opt, const gnsstime::FixSnapshot& fix,
                    uint32_t fixEpochUtc, std::string& outUrl,
                    std::string& reason) {
  outUrl.clear();
  reason.clear();

  if (opt.baseUrl.empty() || opt.uniqueId.empty()) {
    reason = "the ingest endpoint or the tracker id is not configured";
    return false;
  }
  if (!fix.valid) {
    reason = "no valid GNSS fix: nothing was sent";
    return false;
  }
  if (!finiteValue(fix.latitude) || !finiteValue(fix.longitude)) {
    reason = "the fix coordinates are not finite: nothing was sent";
    return false;
  }
  if (fix.latitude < -90.0 || fix.latitude > 90.0 || fix.longitude < -180.0 ||
      fix.longitude > 180.0) {
    reason = "the fix coordinates are out of range: nothing was sent";
    return false;
  }
  if (fix.latitude == 0.0 && fix.longitude == 0.0) {
    reason = "the fix is the (0,0) default: nothing was sent";
    return false;
  }
  if (fixEpochUtc == 0) {
    reason = "the fix has no valid UTC time: nothing was sent";
    return false;
  }
  if (opt.nowEpochUtc != 0) {
    const uint32_t age = fixEpochUtc > opt.nowEpochUtc
                             ? fixEpochUtc - opt.nowEpochUtc
                             : opt.nowEpochUtc - fixEpochUtc;
    if (age > opt.maxFixAgeSec) {
      reason = "the fix is not fresh relative to the trusted UTC: nothing was sent";
      return false;
    }
  }

  std::string url = opt.baseUrl;
  url += "?id=";
  url += urlEncodeId(opt.uniqueId);
  url += "&lat=";
  url += fmtFixed(fix.latitude, 6);
  url += "&lon=";
  url += fmtFixed(fix.longitude, 6);
  url += "&timestamp=";
  url += std::to_string(fixEpochUtc);
  // Optional fields: appended ONLY when their validity flag is set.
  if (fix.speedValid && finiteValue(fix.speedKmh) && fix.speedKmh >= 0.0) {
    // Traccar OsmAnd decoder reads `speed` in KNOTS; the GNSS value is km/h.
    url += "&speed=";
    url += fmtFixed(fix.speedKmh / parsers::kKnotsToKmh, 2);
  }
  if (fix.courseValid && finiteValue(fix.courseDeg)) {
    url += "&bearing=";
    url += fmtFixed(fix.courseDeg, 1);
  }
  if (fix.altitudeValid && finiteValue(fix.altitudeM)) {
    url += "&altitude=";
    url += fmtFixed(fix.altitudeM, 1);
  }
  // MEASUREMENT quality carried END TO END (measurement -> queue -> HTTP). These
  // are DOP values (dimensionless) and a policy label -- NEVER a metre accuracy
  // (HDOP is NOT converted to accuracy). The official Traccar OsmAnd decoder
  // (commit 77b4b1354d64dece8a425f8c2a8923a20393b642) reads `hdop` as the standard
  // HDOP field (Position.KEY_HDOP) and stores ANY other query key as a custom
  // attribute, so `pdop`/`quality` travel with it too. That the protocol ACCEPTS
  // these fields is one fact; that OUR server STORES/SHOWS them is verified
  // SEPARATELY and is never claimed here.
  if (fix.qualityValid) {
    if (fix.hdop > 0.0 && finiteValue(fix.hdop)) {
      url += "&hdop=";
      url += fmtFixed(fix.hdop, 2);
    }
    if (fix.pdop > 0.0 && finiteValue(fix.pdop)) {
      url += "&pdop=";
      url += fmtFixed(fix.pdop, 2);
    }
    if (fix.qualityClass >= 0) {
      url += "&quality=";
      url += (fix.qualityClass ==
              static_cast<int>(trackpolicy::QualityClass::Fair))
                 ? "fair"
                 : "good";
    }
  }

  outUrl = url;
  reason = "a valid ingest URL was built";
  return true;
}

void run(AtClient& at, const Options& opt, const gnsstime::FixSnapshot& fix,
         uint32_t fixEpochUtc, Result& out, StageFn onStage, void* ctx) {
  out = Result();
  out.ran = true;

  // Fail closed: an EXPERIMENTAL authorized request applied an HTTP USERDATA
  // header and the A76XX manual documents no clearing/overwriting method
  // (AT+HTTPTERM's effect is unverified). Sending a request could carry that
  // header to ANOTHER target, so NOTHING is transmitted here. The normal
  // tracking path never enables the experimental mode, so this guard is inert
  // unless that path was explicitly used.
  if (httpstest::authorizationBarrierActive()) {
    out.blockedByAuthBarrier = true;
    out.reason =
        "blocked: an experimental authorized request applied an HTTP USERDATA "
        "header whose removal is not documented/verified; NO request was sent";
    return;
  }

  // --- 1) WEB ROOT reachability: must be HTTP 200 (unless already confirmed) -
  // The continuous tracker checks reachability ONCE at startup and then passes
  // requireRootOk=false, so the web root is NOT re-fetched before every send.
  if (opt.requireRootOk) {
    reportStage(onStage, ctx, "check server web root (https)");
    httpstest::Plan rp;
    rp.url = opt.rootUrl;
    rp.sslCfgId = opt.sslCfgId;
    rp.handshakeTimeoutMs = opt.handshakeTimeoutMs;
    rp.handshakeTries = opt.handshakeTries;
    rp.commandTimeoutMs = opt.commandTimeoutMs;
    rp.urcTimeoutMs = opt.urcTimeoutMs;
    rp.retries = opt.retries;

    httpstest::Result rr;
    httpstest::run(at, rp, rr, onStage, ctx);
    out.desynced = rr.desynced;
    out.rootStatus = rr.parsed ? rr.status : -1;
    out.reachable = rr.parsed && rr.status == 200;
    if (out.desynced) {
      out.reason = "the AT channel lost sync during the web-root check";
      return;
    }
    if (!out.reachable) {
      out.reason = rr.parsed
                       ? "the server web root did not return HTTP 200; NO position "
                         "was sent"
                       : "the server web-root result was inconclusive; NO position "
                         "was sent";
      return;
    }
  }

  // --- 2) Build+validate the ingest URL (pure; sends nothing) --------------
  reportStage(onStage, ctx, "build ingest URL (validated)");
  std::string url;
  std::string buildReason;
  out.urlBuilt = buildIngestUrl(opt, fix, fixEpochUtc, url, buildReason);
  if (!out.urlBuilt) {
    out.reason = buildReason;  // the URL (and its coordinates) is never logged
    return;
  }

  // --- 3) The ONE position GET over the verified TLS context ---------------
  reportStage(onStage, ctx, "send ONE position (https)");
  {
    httpstest::Plan pp;
    pp.url = url;
    pp.sslCfgId = opt.sslCfgId;
    pp.handshakeTimeoutMs = opt.handshakeTimeoutMs;
    pp.handshakeTries = opt.handshakeTries;
    pp.commandTimeoutMs = opt.commandTimeoutMs;
    pp.urcTimeoutMs = opt.urcTimeoutMs;
    pp.retries = opt.retries;

    httpstest::Result pr;
    httpstest::run(at, pp, pr, onStage, ctx);
    out.desynced = pr.desynced;
    out.sent = pr.actionAccepted;
    out.parsed = pr.parsed;
    out.status = pr.parsed ? pr.status : -1;
    // The transport's OWN verdict travels alongside the raw code (a 7xx module
    // error is a TLS failure, never an HTTP status). The caller keeps the two
    // facts apart instead of re-deriving one from the other.
    out.tlsTransportFailed = (pr.tlsTransport == httpstest::Outcome::Fail);
    if (out.desynced) {
      out.reason = "the AT channel lost sync while sending the position";
      return;
    }
    if (!pr.parsed) {
      out.reason = "no usable +HTTPACTION for the position request (inconclusive)";
    } else if (pr.status >= 100 && pr.status <= 599) {
      out.reason = "the server accepted the position request (HTTP " +
                   std::to_string(pr.status) +
                   "); the map/server record is verified SEPARATELY";
    } else {
      out.reason =
          "the position request failed before an HTTP status (A76XX code " +
          std::to_string(pr.status) + ")";
    }
  }
}

}  // namespace posreport
