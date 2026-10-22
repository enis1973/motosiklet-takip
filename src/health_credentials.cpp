#include "health_credentials.h"

#include <algorithm>

#if defined(ARDUINO)
#include <Preferences.h>
#endif

namespace healthcred {
namespace {

// Overwrite before releasing: std::string::clear() alone leaves the bytes in the
// buffer.
void wipe(std::string& s) {
  if (!s.empty()) {
    std::fill(s.begin(), s.end(), '\0');
  }
  s.clear();
}

// Printable ASCII only, and NOT '"' / '\\' -- both would let a stored value
// break or inject the `X-Moto-Auth: <value>` header line. A space is excluded
// too: it is not part of a header value and only hides a malformed entry.
bool isHeaderSafe(char c) {
  const unsigned char u = static_cast<unsigned char>(c);
  if (u < 0x21 || u > 0x7E) {
    return false;  // control chars, space, DEL, and every non-ASCII byte
  }
  return c != '"' && c != '\\';
}

}  // namespace

bool validate(const std::string& value, std::string& why) {
  why.clear();
  if (value.empty()) {
    why = "credential is empty";
    return false;
  }
  if (value.size() > kMaxCredentialLen) {
    why = "credential is too long";
    return false;
  }
  for (const char c : value) {
    if (!isHeaderSafe(c)) {
      // VALUE-FREE: the offending character is never echoed.
      why = "credential contains a forbidden character";
      return false;
    }
  }
  return true;
}

bool provide(Store& store, std::string& out, std::string& why) {
  out.clear();
  why.clear();

  if (!store.openReadOnly()) {
    // A MISSING namespace lands here: it is never created on a read.
    why = "credential store is not readable (namespace absent or NVS unavailable)";
    return false;
  }

  std::string value;
  const bool present = store.read(value);
  store.close();  // released on EVERY path after a successful open

  if (!present) {
    why = "credential is missing";
    return false;
  }
  if (!validate(value, why)) {
    wipe(value);
    return false;
  }
  out.swap(value);  // the caller owns the only copy now ...
  wipe(value);      // ... and this local is empty after the swap
  return true;
}

bool provideFn(std::string& out, std::string& why, void* ctx) {
  Store* store = static_cast<Store*>(ctx);
  if (store == nullptr) {
    out.clear();
    why = "credential store is not wired";
    return false;
  }
  return provide(*store, out, why);
}

#if defined(ARDUINO)

namespace {

// Device store: NVS, READ-ONLY, SEPARATE namespace ("mhcred").
class NvsStore final : public Store {
 public:
  bool openReadOnly() override {
    // readOnly == true maps to nvs_open(NVS_READONLY): a missing namespace
    // returns an error and is NEVER created. This class has no write call.
    ok_ = prefs_.begin(kNvsNamespace, /*readOnly=*/true);
    return ok_;
  }

  bool read(std::string& out) override {
    out.clear();
    if (!ok_) {
      return false;
    }
    // The value is a STRING: its length must come from getString() (a BLOB-only
    // getBytesLength() would report 0 for a string key).
    const String v = prefs_.getString(kNvsKey, String());
    if (v.length() == 0) {
      return false;
    }
    if (v.length() > kMaxCredentialLen) {
      return false;  // bounded read: an oversized value is never accepted
    }
    out.assign(v.c_str(), v.length());
    return true;
  }

  void close() override {
    if (ok_) {
      prefs_.end();
    }
    ok_ = false;
  }

 private:
  Preferences prefs_;
  bool ok_ = false;
};

}  // namespace

Store& deviceStore() {
  static NvsStore store;
  return store;
}

#else

namespace {

// HOST build: no flash, no NVS -- and therefore NO credential. Every call
// fails, so a host binary can never present an identity.
class UnavailableStore final : public Store {
 public:
  bool openReadOnly() override { return false; }
  bool read(std::string&) override { return false; }
  void close() override {}
};

}  // namespace

Store& deviceStore() {
  static UnavailableStore store;
  return store;
}

#endif

}  // namespace healthcred
