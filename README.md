# motosiklet-takip — ESP32-S3-A7670E-4G diagnostic firmware

Diagnostics-only Arduino/PlatformIO sketch for the **Waveshare
ESP32-S3-A7670E-4G** (ESP32-S3R8 + A7670E Cat-1 4G).

> **Status / honesty note**
> * This is **diagnostics only**. There is no tracking, no HTTP/Traccar upload,
>   no relay control and no engine cut-off.
> * **The code compiles.** A PlatformIO Core build of `env:esp32-s3-a7670e-4g`
>   finishes with `[SUCCESS]` (command and full output in
>   [`docs/hardware-verification.md`](docs/hardware-verification.md#8-build-verification-status)).
>   It has **not been tested on real hardware** (no board was available) and was
>   **not flashed**, so no "works on device" claim is made. Build and device
>   steps are below / in
>   [`docs/device-test-checklist.md`](docs/device-test-checklist.md).
> * **54 hardware-free host tests pass** (`pio test -e native`): GNSS
>   valid/invalid/empty data, registration answers, IMEI masking/redaction and
>   the AT-client edge cases (continuous data, long line, timeout, late
>   response). They run on the PC and need **no board**. Details:
>   [`docs/hardware-verification.md`](docs/hardware-verification.md#82-hardware-free-host-tests).
> * **Correctness fixes from the source review are in this revision**: bounded
>   AT reads, strict timeouts under continuous data, size-limited responses that
>   never count a truncated answer as success, retry-counter overflow
>   protection, a late-response (quiet-line) guard, strict
>   IMEI/GNSS/registration parsing, and no raw IMEI on any log path. **Pins,
>   flash settings and the diagnostic scope are unchanged.**
> * **One item is still open**: the `16MB` flash setting versus the "8 MB" board
>   profile shown by the build log — see
>   [Open items](#open-items-pending-checks). Hardware settings are unchanged.
> * Verified pins, board revisions and all source URLs are in
>   [`docs/hardware-verification.md`](docs/hardware-verification.md). Anything
>   unverified is deliberately disabled.

---

## What it checks

1. Modem **AT communication**
2. **Modem / firmware** information (`ATI`, `AT+CGMI`, `AT+CGMM`, `AT+CGMR`)
3. **IMEI** — read-only, `AT+CGSN` only, masked in the log
4. **SIM status** (`AT+CPIN?`); if a PIN is required it says so and **never tries it**
5. **Network registration** (`AT+CREG?` / `AT+CGREG?` / `AT+CEREG?`), parsed
   field by field, plus **signal** (`AT+CSQ`) and operator (`AT+COPS?`).
   Query success is reported **separately** from actually being registered, and
   `RSSI 99` is shown as "signal unknown" — never as "not attached".
6. **GNSS** — confirmed from the official manuals; powers on with
   `AT+CGNSSPWR=1` and reads a fix with `AT+CGPSINFO` (optional
   `AT+CGNSSINFO`). Every `+CGPSINFO` field is validated (N/S/E/W, degree and
   minute ranges); empty, incomplete or corrupt data **never** produces a fix.
7. A clear **`[PASS]` / `[FAIL]` / `[SKIP]` / `[UNKNOWN]` summary**. Anything
   that was not measured is `SKIP`, and anything inconclusive is `UNKNOWN`
   rather than a false pass.

Everything runs **once per boot**. Every exchange is bounded in **time** and in
**bytes**, so a stuck or endlessly chattering modem cannot hang the firmware or
blow up a buffer. Worst-case GNSS wait: about **3 minutes** (arithmetic in
[`docs/hardware-verification.md`](docs/hardware-verification.md#51-gnss-bounded-wait-time)).

## What it deliberately does *not* do

- Write or clone the IMEI (`AT+SIMEI` is never used)
- Expose a free-form, interactive AT console
- Store API keys, passwords or SIM PINs in source
- Send data to Traccar/HTTP, switch relays or stop an engine
- Drive any **unverified** hardware pin (see the modem-power note below)

---

## Hardware

| Item | Notes |
|---|---|
| Board | Waveshare ESP32-S3-A7670E-4G (revisions V1 and V2 both supported) |
| Modem UART | ESP32 `GPIO17` (RX) / `GPIO18` (TX), 115200 8N1 — verified |
| Serial monitor | on-board CH343 USB-to-UART (ESP32 UART0), 115200 |
| Needed to test | USB-C cable, LTE antenna, GNSS antenna (IPEX1), activated data SIM |
| DIP switches | **4G = ON**; USB setting irrelevant for this UART diagnostic |

**Software modem power control is intentionally disabled.** Official sources
disagree about the GPIO (`GPIO33`/`GPIO22`/`GPIO21`), so the firmware drives no
power pin — use the "4G" DIP switch. Details:
[`docs/hardware-verification.md`](docs/hardware-verification.md).

---

## Requirements

- [PlatformIO](https://platformio.org/install) — either the VS Code extension
  (recommended) or PlatformIO Core:
  ```bash
  pip install -U platformio
  ```
- USB serial driver for the **CH343** bridge (Windows usually installs it
  automatically; a driver is also linked from the Waveshare Resources page).

No external libraries are required for the device build (the diagnostic uses
only the Arduino core). The host test run uses PlatformIO's bundled Unity.

---

## Build, flash and monitor

```bash
# from the project root
pio run                       # compile
pio run --target upload       # flash (auto-detects the port)
pio run --target monitor      # open the serial monitor at 115200

# hardware-free host tests (no board needed)
pio test -e native
```

If the port is not auto-detected:

```bash
pio run --target upload --upload-port COM5
pio device monitor -b 115200 --port COM5
```

**If flashing fails**, force download mode: hold **BOOT**, press **RESET**,
release **RESET**, then release **BOOT**.

> On a machine without a compiler on `PATH`, the host tests additionally need a
> host toolchain. This project used PlatformIO's `platformio/toolchain-gccmingw32`
> package; see
> [`docs/hardware-verification.md`](docs/hardware-verification.md#82-hardware-free-host-tests).

---

## Expected serial output (shape)

```
========================================================
MOTORCYCLE TRACKER - MODEM DIAGNOSTICS (diagnostics-only release)
========================================================
--- Build / chip information ---
  Chip       : ESP32-S3
  ...
--- Configured modem link (see docs/hardware-verification.md) ---
  UART       : RX=GPIO17  TX=GPIO18  @ 115200 8N1
  ...
--- 1) Modem AT communication ---
  Modem replied with OK.
--- 2) Modem / firmware information ---
  > ATI  (module identification)
    ...
--- 3) IMEI (read-only, AT+CGSN) ---
  IMEI: 1234*********45
--- 4) SIM status (AT+CPIN?) ---
  State: READY
--- 5) Network registration and signal ---
  > AT+CREG?  (circuit-switched (CS))
    stat=1  ->  registered (home network)
  ...
--- 6) GNSS (integrated in the A7670E, controlled over AT) ---
  ...
--- Summary ---
  [PASS]    Modem AT communication
  [PASS]    Modem & firmware info
  [PASS]    Network registration -- CS=registered (home network)
  [UNKNOWN] Signal (AT+CSQ) -- RSSI 99: signal unknown (this is not a registration statement)
  ...
  > Legend: [PASS] verified, [FAIL] verified failure, [SKIP] not measured,
  >         [UNKNOWN] measured but inconclusive.
```

Actual values depend on the SIM, coverage and antenna placement. GNSS needs an
open-sky view; the first fix can take about a minute.

---

## Configuration

All tunables live in [`src/config.h`](src/config.h):

- `MODEM_UART_RX_PIN` / `MODEM_UART_TX_PIN` / `MODEM_UART_BAUD` — verified pins
- timeouts, retries, wake-up attempts (all bounded)
- `AT_LINE_MAX_BYTES` / `AT_RESPONSE_MAX_BYTES` — response size caps; exceeding
  them is a **reported error**, never a success
- `AT_LINE_SILENCE_MS` / `AT_LINE_SILENCE_MAX_MS` — the quiet-line guard that
  stops a delayed answer from a previous command being credited to the next one
- `AT_RETRY_CAP` — hard cap on extra attempts per command (also prevents any
  retry-counter overflow)
- `GNSS_FIX_ATTEMPTS` / `GNSS_FIX_INTERVAL_MS` — see the bounded-wait arithmetic
- `REVEAL_IMEI_IN_LOG` — keep `false` outside a private local session
- `MODEM_POWER_PIN` — leave `-1` (disabled) unless you have verified the GPIO
  for **your** board revision

---

## Project structure

```
platformio.ini              PlatformIO envs: device build + [env:native] host tests
.gitignore                  ignores .pio/, editor files and local secrets
README.md                   this file
docs/
  hardware-verification.md  verified pins, revisions, source URLs, gaps, build/tests
  device-test-checklist.md  step-by-step on-device test + result table
src/
  main.cpp                  setup(): banner + run diagnostics once
  config.h                  pins, timeouts, retries, AT limits, safety switches
  logger.h                  readable serial output (delegates IMEI masking)
  at_stream.h               Arduino-free byte-stream + clock abstraction (testable)
  arduino_at_stream.h       HardwareSerial adapter (the only UART touch point)
  at_client.h/.cpp          bounded AT client (no console, fixed commands)
  parsers.h/.cpp            Arduino-free parsing: IMEI, network, CSQ, GNSS
  diagnostics.h/.cpp        the six diagnostic sections + summary
test/
  test_parsers/             host tests: GNSS, registration, CSQ, IMEI masking
  test_at_client/           host tests: timeouts, size limits, late responses
```

`src/at_client.cpp` and `src/parsers.cpp` are deliberately free of Arduino
includes, which is what makes them runnable on the host without a board.

---

## Privacy and safety rules honoured by this release

- The IMEI is read with `AT+CGSN` **only** and **masked** in the log by default.
- A raw `AT+CGSN` answer is **never printed** — not on success, and not on a
  failure or a parse error (it could contain a partial IMEI).
- IMEI-like digit runs (14–17 digits) are **redacted from every other raw modem
  line** before printing, so `ATI`, `AT+COPS?` and error dumps cannot leak one.
- The modem **PIN is never attempted**; a locked SIM is reported, not bypassed.
- No secrets (API keys, passwords, SIM PIN) exist in the source.
- No IMEI writing, no HTTP/Traccar, no relay, no engine cut-off.
- Unverified hardware settings (including the modem-power GPIO) are not enabled.

---

## Open items (pending checks)

Known discrepancies to resolve **later**. Nothing here changes hardware
behaviour in this release: no pin, baud, timeout or flash setting was modified.

1. **16 MB flash setting vs. the "8 MB" profile shown by the build.**
   [`platformio.ini`](platformio.ini:34) sets `board_build.flash_size = 16MB`
   (the W25Q128 / PY25Q128HA fitted on the board is a 16 MB part — see
   [`docs/hardware-verification.md`](docs/hardware-verification.md)), yet
   `pio run` still reports the base board manifest:

   ```
   PLATFORM: Espressif 32 (7.1.3) > Espressif ESP32-S3-DevKitC-1-N8 (8 MB QD, No PSRAM)
   HARDWARE: ESP32S3 240MHz, 320KB RAM, 8MB Flash
   Flash: [=         ]   9.1% (used 304885 bytes from 3342336 bytes)
   ```

   The "N8" profile and the **default partition table** come from the
   `esp32-s3-devkitc-1` board manifest, so the firmware currently links against
   a ~3.19 MB `app` partition and the log still says "8MB Flash". To be checked
   on real hardware: whether the image really uses the full 16 MB, and whether
   an explicit partition table / `board_upload.flash_size` is needed. Do **not**
   change it in this release — see §8.1 of
   [`docs/hardware-verification.md`](docs/hardware-verification.md).
2. **On-device test still pending** — follow
   [`docs/device-test-checklist.md`](docs/device-test-checklist.md).

---

## Attribution

Hardware facts and AT/GNSS command support were verified against official
Waveshare documentation, schematics, example code and the SIMCom A76XX manuals.
See the full source index in
[`docs/hardware-verification.md`](docs/hardware-verification.md).
All trademarks belong to their respective owners.
