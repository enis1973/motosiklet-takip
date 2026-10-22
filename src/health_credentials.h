#pragma once

#include <cstddef>
#include <string>

// ---------------------------------------------------------------------------
// RUNTIME DEVICE CREDENTIAL for the health report (`X-Moto-Auth`).
//
// This module ONLY READS a value that the operator provisioned out of band.
//
// WHAT IT IS *NOT* (do not describe it otherwise):
//   * NOT a provisioning mechanism. There is no write/erase method on the
//     `Store` seam and none is implemented: this module cannot create, set,
//     rotate or delete a credential, and it does not generate a token;
//   * NOT a "secure vault" / "encrypted safe". The device store is ESP32 NVS,
//     i.e. plain flash storage. FLASH ENCRYPTION HAS NOT BEEN VERIFIED on this
//     device, so the value must be assumed readable by anyone with flash access;
//   * NOT a firmware constant. The value is never compiled in, never a config.h
//     entry, and never defaults to anything.
//
// CONTRACT (healthsend::CredentialFn)
//   `provide()` fills `out` with the BARE header value for exactly ONE request.
//   On ANY failure it returns false with a VALUE-FREE `why` (no value, no
//   prefix, no character echo, no length hint), so the caller blocks the send
//   and NOT ONE AT byte is transmitted.
//
// The value is never logged, never put in Status/LOG_DUMP, never part of the
// query/URL and never stored in a firmware constant.
// ---------------------------------------------------------------------------

namespace healthcred {

// The SEPARATE namespace this module owns. Only the health credential lives
// here; nothing else in the firmware reads or writes it. It is opened
// READ-ONLY, so a missing namespace is an ERROR and is NEVER created.
constexpr const char* kNvsNamespace = "mhcred";
constexpr const char* kNvsKey = "token";

// The receiver accepts at most 128 bytes of header value (MAX_AUTH_BYTES), so a
// longer value could never be accepted and is refused HERE instead.
constexpr size_t kMaxCredentialLen = 128;

// Storage seam. The device implementation reads NVS READ-ONLY; the host tests
// inject a fake. Note there is deliberately NO write path in this interface.
class Store {
 public:
  virtual ~Store() {}
  // Opens the namespace READ-ONLY. MUST NOT create it.
  virtual bool openReadOnly() = 0;
  // Reads the credential. False = missing or unreadable.
  virtual bool read(std::string& out) = 0;
  // Releases the handle. Must be safe to call after a failed open.
  virtual void close() = 0;
};

// Pure: true only for a non-empty value of at most kMaxCredentialLen bytes made
// of printable ASCII (0x21..0x7E) WITHOUT `"` or `\` -- i.e. a value that
// cannot inject a second header line or break the header formatting.
bool validate(const std::string& value, std::string& why);

// Reads through `store`, validates, and wipes its own copy of the value on
// every failing path. `out` is left EMPTY unless the call returns true.
bool provide(Store& store, std::string& out, std::string& why);

// healthsend::CredentialFn-compatible trampoline (`ctx` = Store*).
bool provideFn(std::string& out, std::string& why, void* ctx);

// The process-wide device store (NVS, read-only). On a HOST build it always
// fails to open, so a host binary can never present a credential.
Store& deviceStore();

}  // namespace healthcred
