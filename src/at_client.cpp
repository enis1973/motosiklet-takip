#include "at_client.h"

#include <cstring>

// ---------------------------------------------------------------------------
// Implementation notes (see the rules in at_client.h):
//
//  * `waitForSilence()` is the "late response" guard. It is used both to clear
//    stale input and to prove the line is idle BEFORE a command is sent. If it
//    cannot prove that, the exchange is refused with Status::BusyLine instead
//    of risking that a previous command's delayed answer is counted as this
//    command's success.
//    A quiet line REDUCES the risk but is NOT a guarantee of synchronisation,
//    so silence alone is never trusted: it is backed by the latch below.
//  * If an attempt ends in a timeout or a response overflow, the modem may still
//    emit the previous answer later. The client therefore latches a
//    DESYNCHRONISED state (`_desynced`): the automatic retry is abandoned and
//    every later send() fails with Status::Desynchronized without transmitting
//    anything. A stale "OK" can thus never be reported as a new PASS.
//  * Every read loop carries its own deadline check so that a modem which
//    streams data continuously (available() never returns 0) still terminates.
//  * Line length and total response length are capped; an overflow aborts the
//    exchange with a descriptive error and the partial data is discarded.
//  * The exchange ends at the FIRST terminal result.
// ---------------------------------------------------------------------------

namespace {

constexpr uint32_t kPollDelayMs = 1;
constexpr uint32_t kInterAttemptDelayMs = 100;

// Whitespace trim (replaces Arduino's String::trim, keeps this file Arduino-free).
std::string trim(const std::string& s) {
  size_t begin = 0;
  size_t end = s.size();
  while (begin < end && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r' ||
                         s[begin] == '\n')) {
    ++begin;
  }
  while (end > begin &&
         (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' ||
          s[end - 1] == '\n')) {
    --end;
  }
  return s.substr(begin, end - begin);
}

// Terminal error lines recognized by the A76XX family.
bool isErrorLine(const std::string& line) {
  return line.compare(0, 5, "ERROR") == 0 ||
         line.compare(0, 10, "+CME ERROR") == 0 ||
         line.compare(0, 10, "+CMS ERROR") == 0;
}

// --- Secret scrubbing -------------------------------------------------------
// A command whose argument is a secret (a bearer token, for example) may still
// be echoed by the modem. The echo is reported back inside `response`, so every
// reported value is scrubbed BEFORE it leaves the client. The replacement is a
// fixed marker: length and content must not be recoverable from the output.
constexpr char kSecretMask[] = "***";

// Minimum length of a leading fragment of the secret that is scrubbed even when
// the modem did NOT echo the command prefix -- a mangled/truncated echo can
// leave only a few bytes behind. Deliberately small: over-masking a response is
// harmless, leaking a credential is not.
constexpr size_t kPartialLeakMin = 4;

void replaceAll(std::string& text, const std::string& needle, const char* replacement) {
  if (needle.empty()) {
    return;
  }
  const std::string repl(replacement);
  size_t pos = 0;
  while ((pos = text.find(needle, pos)) != std::string::npos) {
    text.replace(pos, needle.size(), repl);
    pos += repl.size();
  }
}

// Replaces the tail of every line that STARTS with the NON-SECRET prefix.
// Matching on the prefix (never on the secret) is what makes a TRUNCATED echo
// safe: any echo that carries secret bytes also carries the whole prefix.
void maskEchoLines(std::string& text, const std::string& prefix) {
  if (prefix.empty()) {
    return;
  }
  size_t start = 0;
  while (start < text.size()) {
    const size_t nl = text.find('\n', start);
    const size_t lineEnd = (nl == std::string::npos) ? text.size() : nl;
    const std::string line = trim(text.substr(start, lineEnd - start));
    if (line.size() >= prefix.size() && line.compare(0, prefix.size(), prefix) == 0) {
      const std::string masked = prefix + kSecretMask;
      text.replace(start, lineEnd - start, masked);
      start += masked.size();
    } else {
      start = lineEnd + 1;
    }
    if (nl == std::string::npos) {
      break;
    }
  }
}

// A resync is trusted ONLY when the answer to our fixed "AT" carries no payload:
// either an empty response (echo off) or one whose every non-empty line is
// exactly the echoed "AT". A preceding payload line (e.g. a late
// "+CGPSINFO: ... OK" from the command that timed out) means the old answer was
// still pending, so the channel is NOT proven in sync.
bool isCleanAtAck(const std::string& response) {
  size_t pos = 0;
  while (pos < response.size()) {
    const size_t nl = response.find('\n', pos);
    const std::string seg = (nl == std::string::npos)
                                ? response.substr(pos)
                                : response.substr(pos, nl - pos);
    const std::string line = trim(seg);
    if (!line.empty() && line != "AT") {
      return false;
    }
    if (nl == std::string::npos) {
      break;
    }
    pos = nl + 1;
  }
  return true;
}

}  // namespace

const char* at::statusText(at::Status status) {
  switch (status) {
    case at::Status::Ok:
      return "ok";
    case at::Status::ModemError:
      return "modem error";
    case at::Status::Timeout:
      return "timeout";
    case at::Status::LineOverflow:
      return "response line too long";
    case at::Status::ResponseOverflow:
      return "response too large";
    case at::Status::BusyLine:
      return "line not quiet";
    case at::Status::InvalidArgument:
      return "invalid argument";
    case at::Status::Desynchronized:
      return "channel desynchronised (restart the device)";
  }
  return "unknown";
}

AtClient::AtClient(at::ByteStream& stream,
                   at::NowFn now,
                   at::DelayFn delayFn,
                   const at::Limits& limits)
    : _stream(stream), _now(now), _delay(delayFn), _limits(limits) {}

void AtClient::begin() {
  _stream.begin();
  _delay(50);
  // Bounded flush of whatever the modem emitted before we started. The result
  // is intentionally ignored here: the per-command guard is what matters.
  (void)waitForSilence();
}

bool AtClient::waitForSilence() {
  if (_limits.silenceMaxWaitMs == 0) {
    return false;  // no way to prove silence -> caller must treat it as failure
  }

  const uint32_t start = _now();
  uint32_t lastData = start;

  while ((uint32_t)(_now() - start) < _limits.silenceMaxWaitMs) {
    bool gotData = false;
    while (_stream.available() > 0) {
      // Bounded even while bytes keep arriving: without this the discard loop
      // itself could spin forever on a permanently busy line.
      if ((uint32_t)(_now() - start) >= _limits.silenceMaxWaitMs) {
        break;
      }
      (void)_stream.read();
      gotData = true;
      lastData = _now();
    }

    if (!gotData && (uint32_t)(_now() - lastData) >= _limits.silenceMs) {
      return true;
    }
    _delay(kPollDelayMs);
  }
  return false;
}

at::Status AtClient::readResponse(std::string& response, uint32_t timeoutMs) {
  response.clear();

  // --- Bounded read --------------------------------------------------------
  const uint32_t start = _now();
  std::string line;
  line.reserve(_limits.maxLineBytes);

  at::Status overflowStatus = at::Status::Ok;
  bool terminal = false;
  bool gotOk = false;
  bool gotError = false;
  bool overflowed = false;

  while (!terminal) {
    if ((uint32_t)(_now() - start) >= timeoutMs) {
      break;  // absolute deadline
    }

    bool progressed = false;
    while (_stream.available() > 0) {
      // Deadline re-check INSIDE the drain loop: continuous data must not be
      // able to extend the exchange past `timeoutMs`.
      if ((uint32_t)(_now() - start) >= timeoutMs) {
        break;
      }

      const int raw = _stream.read();
      if (raw < 0) {
        break;
      }
      progressed = true;
      const char c = static_cast<char>(raw);

      if (c == '\n') {
        const std::string complete = trim(line);
        line.clear();
        if (complete.empty()) {
          continue;  // ignore blank/keep-alive lines
        }
        if (complete == "OK") {
          gotOk = true;
          terminal = true;  // first terminal result wins
          break;
        }
        if (isErrorLine(complete)) {
          gotError = true;
          terminal = true;
        }
        response += complete;
        response += '\n';
        if (response.size() > _limits.maxResponseBytes) {
          overflowed = true;
          overflowStatus = at::Status::ResponseOverflow;
          terminal = true;
          break;
        }
      } else if (c != '\r') {
        if (line.size() >= _limits.maxLineBytes) {
          // Cap reached before the line terminator: discard and fail loudly.
          overflowed = true;
          overflowStatus = at::Status::LineOverflow;
          terminal = true;
          break;
        }
        line += c;
      }
    }

    if (terminal || overflowed) {
      break;
    }
    if (!progressed) {
      _delay(kPollDelayMs);
    }
  }

  if (gotOk) {
    return at::Status::Ok;
  }
  if (gotError) {
    return at::Status::ModemError;
  }
  if (overflowed) {
    // A truncated answer must never look like success.
    response.clear();
    return overflowStatus;
  }
  return at::Status::Timeout;
}

bool AtClient::sendOnceRaw(const char* command, std::string& response, uint32_t timeoutMs) {
  response.clear();

  // --- Phase 1: prove the line is quiet ------------------------------------
  if (!waitForSilence()) {
    _lastStatus = at::Status::BusyLine;
    _lastError = "input line never went quiet within " +
                 std::to_string(_limits.silenceMaxWaitMs) +
                 " ms; a late/unsolicited response may still be pending, so this "
                 "command was not trusted";
    return false;
  }

  // --- Phase 2: transmit ---------------------------------------------------
  _stream.write(command, std::strlen(command));
  _stream.write("\r\n", 2);

  // --- Phase 3: bounded read ----------------------------------------------
  const at::Status status = readResponse(response, timeoutMs);
  switch (status) {
    case at::Status::Ok:
      _lastStatus = at::Status::Ok;
      _lastError.clear();
      return true;

    case at::Status::ModemError:
      _lastStatus = at::Status::ModemError;
      _lastError = "modem returned a terminal ERROR line";
      return false;

    case at::Status::LineOverflow:
      _lastStatus = at::Status::LineOverflow;
      _lastError = "response line exceeded " + std::to_string(_limits.maxLineBytes) +
                   " bytes; partial response discarded (NOT treated as success)";
      // The rest of this answer may still be on the wire, so the channel is no
      // longer trusted: retries stop and later commands are blocked.
      _desynced = true;
      return false;

    case at::Status::ResponseOverflow:
      _lastStatus = at::Status::ResponseOverflow;
      _lastError = "response exceeded " + std::to_string(_limits.maxResponseBytes) +
                   " bytes; truncated response discarded (NOT treated as success)";
      _desynced = true;
      return false;

    case at::Status::Timeout:
      _lastStatus = at::Status::Timeout;
      _lastError = "timeout after " + std::to_string(timeoutMs) + " ms";
      // The modem did not answer in time. It may answer LATER, so the next
      // command would risk reading that stale answer as its own result -> lose
      // sync.
      _desynced = true;
      return false;

    default:
      _lastStatus = status;
      _lastError = "unexpected AT status";
      return false;
  }
}

bool AtClient::describeSecret(const char* command, const char* echoPrefix, SecretShape& out) {
  out.prefix.clear();
  out.secret.clear();
  if (command == nullptr || echoPrefix == nullptr) {
    return false;
  }
  const std::string cmd(command);
  const std::string prefix(echoPrefix);
  if (prefix.empty() || cmd.size() <= prefix.size()) {
    return false;
  }
  if (cmd.compare(0, prefix.size(), prefix) != 0) {
    return false;
  }
  out.prefix = prefix;
  out.secret = cmd.substr(prefix.size());
  return true;
}

void AtClient::scrubSecret(std::string& text, const SecretShape& shape) {
  if (text.empty() || shape.prefix.empty() || shape.secret.empty()) {
    return;
  }
  // 1) Drop the whole tail of any echoed command line.
  maskEchoLines(text, shape.prefix);

  // 2) Drop the literal value, and every leading fragment of it that a broken
  //    echo could have left behind. Longest first; over-masking is accepted.
  if (shape.secret.size() <= kPartialLeakMin) {
    replaceAll(text, shape.secret, kSecretMask);
    return;
  }
  for (size_t n = shape.secret.size(); n >= kPartialLeakMin; --n) {
    replaceAll(text, shape.secret.substr(0, n), kSecretMask);
  }
}

bool AtClient::sendOnce(const char* command,
                        std::string& response,
                        uint32_t timeoutMs,
                        const SecretShape* secret) {
  const bool ok = sendOnceRaw(command, response, timeoutMs);
  if (secret != nullptr) {
    // Scrub BOTH reported values: a response is returned to the caller and an
    // error is printed by the diagnostic layer, so either one could leak.
    scrubSecret(response, *secret);
    scrubSecret(_lastError, *secret);
  }
  return ok;
}

bool AtClient::sendImpl(const char* command,
                        std::string& response,
                        uint32_t timeoutMs,
                        uint8_t retries,
                        const SecretShape* secret) {
  // Fail closed: once synchronisation is lost, NOTHING is transmitted. This is
  // what prevents a late answer from a previous command from being reported as
  // this command's result (it can therefore never produce a PASS).
  if (_desynced) {
    response.clear();
    _lastStatus = at::Status::Desynchronized;
    _lastError =
        "AT channel desynchronised by an earlier timeout/oversized response; "
        "no command was sent -- restart the device";
    return false;
  }

  if (command == nullptr || command[0] == '\0') {
    response.clear();
    _lastStatus = at::Status::InvalidArgument;
    _lastError = "empty AT command";
    return false;
  }

  // Clamp and use a counter wider than uint8_t. Looping `uint8_t attempt <=
  // retries` wraps to 0 when retries == 255 and would retry forever.
  uint16_t additional = retries;
  if (additional > _limits.retryCap) {
    additional = _limits.retryCap;
  }
  const uint16_t attempts = static_cast<uint16_t>(additional + 1);

  std::string resp;
  for (uint16_t attempt = 0; attempt < attempts; ++attempt) {
    if (sendOnce(command, resp, timeoutMs, secret)) {
      response = resp;
      return true;
    }

    // Lost sync (timeout / line overflow / response overflow): a retry could read
    // the previous command's late answer as its own, so the automatic retry stops
    // here and the latch blocks every later command too.
    if (_desynced) {
      response = resp;
      return false;
    }

    // Non-recoverable for other reasons: retrying cannot help either.
    if (_lastStatus == at::Status::BusyLine ||
        _lastStatus == at::Status::InvalidArgument) {
      response = resp;
      return false;
    }

    if (static_cast<uint16_t>(attempt + 1) < attempts) {
      _delay(kInterAttemptDelayMs);
    }
  }

  response = resp;
  return false;
}

bool AtClient::send(const char* command,
                    std::string& response,
                    uint32_t timeoutMs,
                    uint8_t retries) {
  return sendImpl(command, response, timeoutMs, retries, nullptr);
}

bool AtClient::sendSecret(const char* command,
                          const char* echoPrefix,
                          std::string& response,
                          uint32_t timeoutMs,
                          uint8_t retries) {
  SecretShape shape;
  if (!describeSecret(command, echoPrefix, shape)) {
    // Fail closed: a shape that does not match would leave the secret visible in
    // a log path, so NOTHING is transmitted.
    response.clear();
    _lastStatus = at::Status::InvalidArgument;
    _lastError =
        "sensitive command refused: the declared non-secret prefix does not "
        "match the command; nothing was transmitted";
    return false;
  }
  return sendImpl(command, response, timeoutMs, retries, &shape);
}

bool AtClient::sendDataAfterPrompt(const char* command,
                                   const uint8_t* data,
                                   size_t len,
                                   std::string& response,
                                   uint32_t promptTimeoutMs,
                                   uint32_t resultTimeoutMs) {
  response.clear();

  if (_desynced) {
    _lastStatus = at::Status::Desynchronized;
    _lastError =
        "AT channel desynchronised by an earlier timeout/oversized response; "
        "no command was sent -- restart the device";
    return false;
  }
  if (command == nullptr || command[0] == '\0' || data == nullptr || len == 0) {
    _lastStatus = at::Status::InvalidArgument;
    _lastError = "empty command or empty data payload";
    return false;
  }

  // Phase 1: the line must be quiet before a prompt-driven download begins.
  if (!waitForSilence()) {
    _lastStatus = at::Status::BusyLine;
    _lastError = "input line never went quiet before the data download";
    return false;
  }

  // Phase 2: transmit the command.
  _stream.write(command, std::strlen(command));
  _stream.write("\r\n", 2);

  // Phase 3: bounded wait for the '>' prompt (or a terminal ERROR).
  bool promptSeen = false;
  bool gotError = false;
  {
    const uint32_t start = _now();
    std::string line;
    line.reserve(_limits.maxLineBytes);
    while (!promptSeen && !gotError &&
           (uint32_t)(_now() - start) < promptTimeoutMs) {
      bool progressed = false;
      while (_stream.available() > 0) {
        if ((uint32_t)(_now() - start) >= promptTimeoutMs) {
          break;
        }
        const int raw = _stream.read();
        if (raw < 0) {
          break;
        }
        progressed = true;
        const char c = static_cast<char>(raw);
        if (c == '>') {
          promptSeen = true;
          break;
        }
        if (c == '\n') {
          const std::string complete = trim(line);
          line.clear();
          if (isErrorLine(complete)) {
            gotError = true;
            break;
          }
        } else if (c != '\r') {
          if (line.size() < _limits.maxLineBytes) {
            line += c;
          }
        }
      }
      if (promptSeen || gotError) {
        break;
      }
      if (!progressed) {
        _delay(kPollDelayMs);
      }
    }
  }

  if (!promptSeen) {
    if (gotError) {
      // The module rejected the download command; the channel is still in sync.
      _lastStatus = at::Status::ModemError;
      _lastError = "data download command rejected before the '>' prompt";
      return false;
    }
    // No prompt within the bound: it is unknown whether the module is waiting
    // for data, so treat it as a lost-sync condition and refuse further sends.
    _desynced = true;
    _lastStatus = at::Status::Timeout;
    _lastError = "no '>' prompt within " + std::to_string(promptTimeoutMs) +
                 " ms; refused to send data (channel desynchronised)";
    return false;
  }

  // Phase 4: send EXACTLY len bytes (never more).
  _stream.write(reinterpret_cast<const char*>(data), len);

  // Phase 5: bounded wait for the terminal result (OK / ERROR).
  const at::Status status = readResponse(response, resultTimeoutMs);
  if (status == at::Status::Ok) {
    _lastStatus = at::Status::Ok;
    _lastError.clear();
    return true;
  }
  if (status == at::Status::ModemError) {
    _lastStatus = at::Status::ModemError;
    _lastError = "modem returned a terminal ERROR after the data download";
    return false;
  }
  if (status == at::Status::Timeout || status == at::Status::LineOverflow ||
      status == at::Status::ResponseOverflow) {
    _desynced = true;  // the late answer cannot be attributed to a later command
  }
  _lastStatus = status;
  _lastError = "data download did not end in a terminal OK";
  return false;
}

size_t AtClient::listen(uint32_t durationMs, LineFn onLine, void* context) {
  if (_desynced) {
    return 0;  // nothing may be read reliably on a lost-sync channel
  }

  const uint32_t start = _now();
  std::string line;
  line.reserve(_limits.maxLineBytes);
  bool dropping = false;
  size_t count = 0;

  while ((uint32_t)(_now() - start) < durationMs) {
    bool progressed = false;
    while (_stream.available() > 0) {
      // Deadline re-check INSIDE the drain loop: a stream that never pauses
      // (exactly the NMEA case) must still terminate at `durationMs`.
      if ((uint32_t)(_now() - start) >= durationMs) {
        break;
      }
      const int raw = _stream.read();
      if (raw < 0) {
        break;
      }
      progressed = true;
      const char c = static_cast<char>(raw);

      if (c == '\n') {
        if (!dropping) {
          const std::string complete = trim(line);
          if (!complete.empty() && onLine != nullptr) {
            onLine(context, complete);
            ++count;
          }
        }
        line.clear();
        dropping = false;
      } else if (c != '\r') {
        if (dropping) {
          continue;  // already discarding the rest of an over-long line
        }
        if (line.size() >= _limits.maxLineBytes) {
          // Over-long line: drop the remainder instead of growing without bound.
          line.clear();
          dropping = true;
        } else {
          line += c;
        }
      }
    }

    if (!progressed) {
      _delay(kPollDelayMs);
    }
  }

  return count;
}

bool AtClient::waitForLine(uint32_t timeoutMs, const char* token, std::string& outLine) {
  outLine.clear();

  if (_desynced) {
    // Nothing may be read reliably on a lost-sync channel.
    _lastStatus = at::Status::Desynchronized;
    _lastError =
        "AT channel desynchronised; not waiting for an unsolicited line -- restart the device";
    return false;
  }
  if (token == nullptr || token[0] == '\0') {
    _lastStatus = at::Status::InvalidArgument;
    _lastError = "empty token for waitForLine";
    return false;
  }

  const uint32_t start = _now();
  std::string line;
  line.reserve(_limits.maxLineBytes);
  bool dropping = false;

  while ((uint32_t)(_now() - start) < timeoutMs) {
    bool progressed = false;
    while (_stream.available() > 0) {
      // Deadline re-check INSIDE the drain loop: a continuously streaming line
      // must still terminate at `timeoutMs`.
      if ((uint32_t)(_now() - start) >= timeoutMs) {
        break;
      }
      const int raw = _stream.read();
      if (raw < 0) {
        break;
      }
      progressed = true;
      const char c = static_cast<char>(raw);

      if (c == '\n') {
        if (!dropping) {
          const std::string complete = trim(line);
          if (!complete.empty() && complete.find(token) != std::string::npos) {
            outLine = complete;
            _lastStatus = at::Status::Ok;
            _lastError.clear();
            return true;  // stop as soon as the awaited line arrives
          }
        }
        line.clear();
        dropping = false;
      } else if (c != '\r') {
        if (dropping) {
          continue;  // already discarding the rest of an over-long line
        }
        if (line.size() >= _limits.maxLineBytes) {
          line.clear();
          dropping = true;
        } else {
          line += c;
        }
      }
    }

    if (!progressed) {
      _delay(kPollDelayMs);
    }
  }

  _lastStatus = at::Status::Timeout;
  _lastError = "no unsolicited line containing the awaited token within " +
               std::to_string(timeoutMs) + " ms";
  return false;  // bounded: an unsolicited stream never latches a desync
}

bool AtClient::sendWhileBusy(const char* command, std::string& response, uint32_t timeoutMs) {
  if (_desynced) {
    response.clear();
    _lastStatus = at::Status::Desynchronized;
    _lastError =
        "AT channel desynchronised; the stop command was not sent -- restart the device";
    return false;
  }

  if (command == nullptr || command[0] == '\0') {
    response.clear();
    _lastStatus = at::Status::InvalidArgument;
    _lastError = "empty AT command";
    return false;
  }

  // Deliberately skip waitForSilence(): the line is busy BY DESIGN (it is the
  // stream we are stopping). Transmit immediately and read the terminal result.
  _stream.write(command, std::strlen(command));
  _stream.write("\r\n", 2);

  const at::Status status = readResponse(response, timeoutMs);
  if (status == at::Status::Ok) {
    _lastStatus = at::Status::Ok;
    _lastError.clear();
    return true;
  }

  // The line is expected to be noisy here, so this does NOT latch desync: the
  // caller is at the end of the sequence and will send nothing it cannot
  // attribute. The failure is still reported honestly.
  if (status == at::Status::ModemError) {
    _lastStatus = at::Status::ModemError;
    _lastError = "stop command was rejected with a terminal ERROR line";
    return false;
  }
  if (status == at::Status::LineOverflow || status == at::Status::ResponseOverflow) {
    _lastStatus = status;
    _lastError = "response overflowed while stopping the stream; stop not confirmed";
    return false;
  }
  _lastStatus = at::Status::Timeout;
  _lastError = "timeout after " + std::to_string(timeoutMs) +
               " ms while stopping the stream; stop not confirmed";
  return false;
}

bool AtClient::sendExpectContains(const char* command,
                                  const char* token,
                                  std::string& response,
                                  uint32_t timeoutMs,
                                  uint8_t retries) {
  if (!send(command, response, timeoutMs, retries)) {
    return false;
  }
  if (token == nullptr || token[0] == '\0') {
    return true;
  }
  return response.find(token) != std::string::npos;
}

bool AtClient::tryResync(uint32_t timeoutMs, uint8_t tries) {
  if (!_desynced) {
    return false;  // nothing to recover on an in-sync channel
  }

  // Bound the number of "AT" attempts (tries == 0 means a single attempt).
  uint16_t attempts = (tries == 0) ? 1u : static_cast<uint16_t>(tries);
  const uint16_t cap = static_cast<uint16_t>(_limits.retryCap) + 1u;
  if (attempts > cap) {
    attempts = cap;
  }

  for (uint16_t i = 0; i < attempts; ++i) {
    std::string response;
    // sendOnce() drains stale input (bounded) BEFORE transmitting, and sends
    // ONLY the fixed "AT". It never transmits data or coordinates.
    if (sendOnceRaw("AT", response, timeoutMs) && isCleanAtAck(response)) {
      _desynced = false;  // the link answered OUR command cleanly -> re-verified
      _lastStatus = at::Status::Ok;
      _lastError.clear();
      return true;
    }
    if (_lastStatus == at::Status::InvalidArgument) {
      break;
    }
    _delay(kInterAttemptDelayMs);
  }

  // Re-verification failed: the latch STAYS set, so every later send() is still
  // refused without transmitting anything.
  _lastStatus = at::Status::Desynchronized;
  _lastError =
      "bounded AT resync failed; the channel is still treated as desynchronised";
  return false;
}
