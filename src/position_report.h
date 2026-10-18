#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "at_client.h"
#include "gnss_time.h"  // gnsstime::FixSnapshot

// ---------------------------------------------------------------------------
// ONE real position report to our Traccar server (Arduino-free, host-testable).
//
// Protocol: the Traccar OsmAnd HTTP GET. The server-side decoder is the OFFICIAL
// Traccar source (src/main/java/org/traccar/protocol/OsmAndProtocolDecoder.java,
// reviewed at commit 77b4b1354d64dece8a425f8c2a8923a20393b642), which defines the
// field units used here:
//     id        : the tracker identifier (NOT the IMEI)
//     lat, lon  : degrees
//     timestamp : Unix epoch SECONDS
//     speed     : KNOTS ("kn")   <- verified in the decoder
//     bearing   : degrees
//     altitude  : metres
//     accuracy  : metres        <- supported by the decoder; NOT used here
//     hdop      : HDOP (DOP, dimensionless) -> decoder's standard Position.KEY_HDOP
//     pdop      : PDOP (DOP, dimensionless) -> the decoder stores any custom key
//     quality   : policy label "good"/"fair" -> the decoder stores any custom key
// hdop/pdop/quality are appended ONLY for a REAL measurement, are DOP values (never
// a metre accuracy), and their STORAGE on our server is verified separately.
//
// This module ONLY builds and sends the request; it never logs the URL, the raw
// AT answer, the IMEI or any credential. Rules:
//   * the request is sent over the EXISTING certificate-verified TLS context
//     (default id 2, ISRG Root X1) via the SAME bounded httpstest transport,
//     which always sends AT+HTTPTERM on every non-desync exit and sends NOTHING
//     after a lost-sync latch;
//   * FIRST a single GET to the server WEB ROOT must answer HTTP 200; otherwise
//     NO position is sent at all;
//   * a position is sent ONLY when the fix is VALID, the coordinates are finite
//     and NOT the (0,0) default, the epoch is non-zero and the fix is FRESH
//     relative to the trusted UTC (when a reference is supplied);
//   * optional fields (speed/bearing/altitude) are appended ONLY when their
//     validity flag is set;
//   * exactly ONE position request is sent; an HTTP 200 here is TRANSPORT
//     acceptance ONLY and is NOT proof that the point appeared on a map -- the
//     server/map record is verified separately.
// ---------------------------------------------------------------------------

namespace posreport {

struct Options {
  std::string rootUrl;        // the server WEB ROOT (no query string)
  std::string baseUrl;        // the /ingest endpoint (no query string)
  std::string uniqueId;       // URL-safe tracker id (NEVER the IMEI)
  int sslCfgId = 2;           // the RSA-verified TLS context
  // When true (default) a single HTTP-200 web-root GET is REQUIRED before any
  // position is sent. The continuous tracker performs that reachability check
  // ONCE at startup and then sets this to false, so it does NOT hit the web root
  // before every send (the caller already confirmed reachability).
  bool requireRootOk = true;
  uint32_t nowEpochUtc = 0;   // trusted "now" for the freshness check (0 = skip)
  uint32_t maxFixAgeSec = 900;// reject a fix older/newer than this vs trusted UTC
  uint32_t handshakeTimeoutMs = 2000;
  uint8_t  handshakeTries = 5;
  uint32_t commandTimeoutMs = 5000;
  uint32_t urcTimeoutMs = 30000;
  uint8_t  retries = 1;
};

struct Result {
  bool ran = false;
  // Fail-closed: an authorized HTTP request installed a USERDATA header whose
  // removal is undocumented/unverified, so NO request was sent here.
  bool blockedByAuthBarrier = false;
  bool reachable = false;   // the server WEB ROOT answered HTTP 200
  int rootStatus = -1;      // HTTP status of the web-root GET (-1 = none)
  bool urlBuilt = false;    // a VALID ingest URL was built (nothing sent yet)
  bool sent = false;        // AT+HTTPACTION for the ingest GET was accepted
  bool parsed = false;      // the ingest +HTTPACTION line carried a usable status
  int status = -1;          // HTTP status of the ingest GET (-1 = none)
  // TRANSPORT vs CODE, kept APART: an A76XX SSL/HTTP module error (e.g. 715
  // handshake, 710 session) is NOT an HTTP answer from the server. This flag
  // records that separate fact so a caller can classify the failure as TLS
  // without decrypting `status`; `status` always carries the RAW code.
  bool tlsTransportFailed = false;
  bool desynced = false;    // lost sync: nothing further was sent
  std::string reason;
};

// Pure: builds the ingest GET URL from a validated fix, or returns false with a
// reason and sends nothing. Never logs; the caller must not print outUrl either.
//   * rejects an invalid fix, non-finite/out-of-range or (0,0) coordinates;
//   * rejects a zero epoch and a fix that is not FRESH vs nowEpochUtc;
//   * URL-encodes the id (only [A-Za-z0-9._-] kept literally).
bool buildIngestUrl(const Options& opt,
                    const gnsstime::FixSnapshot& fix,
                    uint32_t fixEpochUtc,
                    std::string& outUrl,
                    std::string& reason);

using StageFn = void (*)(void* ctx, const char* stage);

// Orchestrates the ONE-shot report:
//   1) a bounded GET to opt.rootUrl (must be HTTP 200, else nothing is sent);
//   2) build+validate the ingest URL;
//   3) a bounded GET to the ingest URL (over the verified TLS context).
// Bounded and desync-safe (the httpstest transport owns timeouts/HTTPTERM).
void run(AtClient& at,
         const Options& opt,
         const gnsstime::FixSnapshot& fix,
         uint32_t fixEpochUtc,
         Result& out,
         StageFn onStage = nullptr,
         void* ctx = nullptr);

}  // namespace posreport
