# motosiklet-takip — ESP32-S3-A7670E-4G diagnostic firmware

First release of the motorcycle tracker: a **diagnostics-only** Arduino/PlatformIO
sketch for the **Waveshare ESP32-S3-A7670E-4G** (ESP32-S3R8 + A7670E Cat-1 4G).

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
5. **Network registration** (`AT+CREG?` / `AT+CGREG?` / `AT+CEREG?`) and
   **signal** (`AT+CSQ`), plus operator (`AT+COPS?`)
6. **GNSS** — confirmed from the official manuals; powers on with
   `AT+CGNSSPWR=1` and reports fix with `AT+CGPSINFO` (optional `AT+CGNSSINFO`)
7. A clear **PASS/FAIL summary** with error explanations

Everything runs **once per boot** with bounded timeouts and limited retries —
there is no infinite wait.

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

No external libraries are required (the diagnostic uses only the Arduino core).

---

## Build, flash and monitor

```bash
# from the project root
pio run                       # compile
pio run --target upload       # flash (auto-detects the port)
pio run --target monitor      # open the serial monitor at 115200
```

If the port is not auto-detected:

```bash
pio run --target upload --upload-port COM5
pio device monitor -b 115200 --port COM5
```

**If flashing fails**, force download mode: hold **BOOT**, press **RESET**,
release **RESET**, then release **BOOT**.

---

## Expected serial output (shape)

```
========================================================
MOTORCYCLE TRACKER - MODEM DIAGNOSTICS (first release)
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
  IMEI: 1234**********56
--- 4) SIM status (AT+CPIN?) ---
  State: READY
--- 5) Network registration and signal ---
  ...
--- 6) GNSS (integrated in the A7670E, controlled over AT) ---
  ...
--- Summary ---
  [PASS] Modem AT communication
  [PASS] Modem & firmware info
  ...
```

Actual values depend on the SIM, coverage and antenna placement. GNSS needs an
open-sky view; the first fix can take about a minute.

---

## Configuration

All tunables live in [`src/config.h`](src/config.h):

- `MODEM_UART_RX_PIN` / `MODEM_UART_TX_PIN` / `MODEM_UART_BAUD` — verified pins
- timeouts, retries, wake-up attempts (all bounded)
- `GNSS_FIX_ATTEMPTS` / `GNSS_FIX_INTERVAL_MS`
- `REVEAL_IMEI_IN_LOG` — keep `false` outside a private local session
- `MODEM_POWER_PIN` — leave `-1` (disabled) unless you have verified the GPIO
  for **your** board revision

---

## Project structure

```
platformio.ini              PlatformIO environment (ESP32-S3, Arduino)
.gitignore                  ignores .pio/, editor files and local secrets
README.md                   this file
docs/
  hardware-verification.md  verified pins, revisions, source URLs, gaps
  device-test-checklist.md  step-by-step on-device test + result table
src/
  main.cpp                  setup(): banner + run diagnostics once
  config.h                  pins, timeouts, retries, safety switches
  logger.h                  readable serial output + IMEI masking
  at_client.h/.cpp          bounded AT client (no console, fixed commands)
  diagnostics.h/.cpp        the six diagnostic sections + PASS/FAIL summary
```

---

## Privacy and safety rules honoured by this release

- The IMEI is read with `AT+CGSN` **only** and **masked** in the log by default.
- The modem **PIN is never attempted**; a locked SIM is reported, not bypassed.
- No secrets (API keys, passwords, SIM PIN) exist in the source.
- No IMEI writing, no HTTP/Traccar, no relay, no engine cut-off.
- Unverified hardware settings (including the modem-power GPIO) are not enabled.

---

## Open items (pending checks)

Known discrepancies to resolve **later**. Nothing here changes hardware
behaviour in this release: no pin, baud, timeout or flash setting was modified.

1. **16 MB flash setting vs. the "8 MB" profile shown by the build.**
   [`platformio.ini`](platformio.ini:17) sets `board_build.flash_size = 16MB`
   (the W25Q128 / PY25Q128HA fitted on the board is a 16 MB part — see
   [`docs/hardware-verification.md`](docs/hardware-verification.md)), yet
   `pio run` still reports the base board manifest:

   ```
   PLATFORM: Espressif 32 (7.1.3) > Espressif ESP32-S3-DevKitC-1-N8 (8 MB QD, No PSRAM)
   HARDWARE: ESP32S3 240MHz, 320KB RAM, 8MB Flash
   Flash: [=         ]   8.2% (used 272913 bytes from 3342336 bytes)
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
