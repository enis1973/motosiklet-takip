# Hardware Verification — Waveshare ESP32-S3-A7670E-4G

Target board: **Waveshare ESP32-S3-A7670E-4G** (ESP32-S3R8 + A7670E Cat-1 4G module)
SKU reported by Waveshare: `26749` (`ESP32-S3-A7670E-4G-EN`).

This document records **what was verified, from which official source, and for
which board revision**. Anything that could not be verified is listed in
[Unverified / missing information](#unverified--missing-information) and is
**not** enabled in the firmware.

> Verification method: all pages and files below were downloaded from
> `waveshare.com` / `docs.waveshare.com` / `files.waveshare.com` on the date of
> this release. Page text, schematic net names and source code were read
> directly. No values were copied from third-party or unofficial sources.

---

## 1. Board revisions (V1 vs V2)

Waveshare ships two revisions of this board. **They differ**, so all
statements below are tagged with the revision they belong to.

| Item | V1 | V2 |
|---|---|---|
| Sold since | up to Dec 2025 | **after December 2025 / from 2026** |
| Silkscreen | (no "V2" mark) | **"V2.0" on the back** |
| Schematic title block | `ESP32-S3-SIM7670X-4G` | `ESP32-S3-A-SIM7670X-4G V2.0` |
| MCU | `ESP32-S3` | `ESP32-S3R8` |
| Modem (schematic) | `A-SIM7670X` | `A7670E-FASE` |
| Camera | OV2640 | OV5640 |
| Battery gauge I²C | SDA `GPIO3` / SCL `GPIO2` | SDA `GPIO15` / SCL `SCL16`→`GPIO16` |
| Example package | "Example V1" | "Example V2" |

Sources:
- <https://docs.waveshare.com/ESP32-S3-A7670E-4G/Resources-And-Documents> (Example V1 / Example V2, "After December 2025")
- <https://docs.waveshare.com/ESP32-S3-A7670E-4G/FAQ> ("If you received the module after New Year 2026, please use the V2 example program"; V2.0 silkscreen; OV5640 vs OV2640)
- <https://docs.waveshare.com/ESP32-S3-A7670E-4G/Arduino> (Camera pin table "V1 Version / V2 Version"; MAX17048 table "Version SDA SCL" → V1 `Wire.begin(3, 2)`, V2 `Wire.begin(15, 16)`)

> **Not determinable in software.** The board does not expose a revision GPIO in
> the official documentation, so the firmware must not branch on the revision.
> The diagnostic works on **both** revisions because the modem UART pins are the
> same (see §2).

---

## 2. Modem UART (ESP32-S3 ↔ A7670E) — VERIFIED (V1 and V2)

| Signal | ESP32-S3 pin | Notes |
|---|---|---|
| UART RX (from modem TX) | **GPIO17** | through on-board level shifter |
| UART TX (to modem RX) | **GPIO18** | through on-board level shifter |
| Frame | **115200 8N1**, no flow control | |

Evidence (all official, all independent of each other):

1. Network check sketch, *exactly this product*:
   <https://files.waveshare.com/wiki/ESP32-S3-A7670E-4G/code/X7670_Network.ino>
   ```cpp
   static const int RXPin = 17, TXPin = 18;
   static const uint32_t GPSBaud = 115200;
   Serial1.begin(GPSBaud, SERIAL_8N1, RXPin, TXPin);
   ```
2. Hard-serial examples (call / SMS / GPS):
   <https://files.waveshare.com/wiki/ESP32-S3-A7670E-4G/code/Hard-serial-esp32-7670.zip>
   (`call.ino`, `sms.ino`, `hard-7670-gps.ino` — all use `RXPin = 17, TXPin = 18`, `115200`)
3. V2 Arduino GNSS example (`ESP32-S3-A-SIM7670X-4G-V2.zip` → `.../GNSS-With-WaveshareCloud/GNSS-With-WaveshareCloud.ino`):
   `static const int RXPin = 17, TXPin = 18;` … `SoftwareSerial ss(RXPin, TXPin);`
4. Schematics — both revisions show ESP32 `GPIO17` / `GPIO18` wired to a
   **`TXB0104PWR` level shifter (U14)** whose other side is the modem UART
   (`TXD1` / `RXD1`):
   - V1: <https://files.waveshare.com/wiki/ESP32-S3-A7670E-4G/ESP32-S3-A-SIM7670X-4G.pdf>
   - V2: <https://files.waveshare.com/wiki/ESP32-S3-A-SIM7670X-4G-HAT/ESP32-S3-A-SIM7670X-4G-V2.pdf>

**Important:** the module UART is **1.8 V** and is level-shifted on-board by
U14. Never connect the ESP32 UART directly to the A7670E pins; use the board
net (GPIO17/GPIO18) only.

---

## 3. Modem power control

### 3.1 Hardware (VERIFIED)

The modem is switched by the **"4G" DIP switch** on the back of the board.

DIP switch functions (official FAQ):

| Switch | Function | Note |
|---|---|---|
| CAM | enable/disable camera | set OFF to disable camera |
| HUB | USB hub driver power | set OFF on battery for low power |
| **4G** | **A7670E module power** | **OFF = module powered off** |
| USB | A7670E module **USB** channel select | OFF = no modem USB access; enables hotspot mode |

Source: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/FAQ>

For this UART-based diagnostic: **"4G" = ON**, USB setting is irrelevant
(the diagnostic never uses the modem USB).

### 3.2 Software power control (NOT VERIFIED — intentionally disabled)

Waveshare also documents software control of the module power, **but the pin is
given inconsistently across official sources**:

| Official source | Claim |
|---|---|
| FAQ (`.../ESP32-S3-A7670E-4G/FAQ`) | *"control it through GPIO33 or GPIO22: GPIO High = module powers on"*; the snippet uses `const int pin = 33;` |
| V2 GNSS Arduino example | `pinMode(21, OUTPUT); digitalWrite(21, HIGH);` |

The V1 schematic instead ties `GPIO33` to `BAT_SET` (charger current select),
and the V2 schematic contains a transistor (`Q9 MMBT3904`, `R30 4.7K`, `R31 47K`)
on the modem `PWRKEY` net whose driving GPIO could not be unambiguously
identified from the exported netlist.

Because these sources **disagree**, the exact GPIO is **not verified** for a
given revision. Following the project rule *"do not enable unverified hardware
settings"*, the firmware **does not drive any power pin**
(`appcfg::MODEM_POWER_PIN = -1`). The user must leave the **"4G" DIP switch ON**
and repower the board.

---

## 4. USB

| Item | Detail | Source |
|---|---|---|
| Programming / serial monitor | on-board **CH343** USB-to-UART on ESP32-S3 **UART0** | ESP-IDF page; schematic (U4 `CH343P`) |
| Modem USB | modem `USB_DN`/`USB_DP` → **`FSUSB42UMX` mux (U12)**, controlled by the **"USB" DIP switch** (`USB_SET`) | V1/V2 schematic |
| ESP32 ↔ modem USB | ESP32-S3 native USB (`GPIO19`/`GPIO20`) is routed to the same mux so the ESP32 can talk to the modem over USB | Product Overview: *"ESP32-S3 USB directly connected to A7670X USB, supporting TinyUSB + PPP"*; schematic |

Sources:
- <https://docs.waveshare.com/ESP32-S3-A7670E-4G> (Hardware Connection Description)
- <https://docs.waveshare.com/ESP32-S3-A7670E-4G/ESP-IDF> ("onboard USB-to-serial chip, the CH343")

> The diagnostic does **not** enable TinyUSB/PPP. It only uses the UART.

---

## 5. GNSS

| Item | Detail | Source |
|---|---|---|
| GNSS engine | **integrated in the A7670E**, controlled over AT commands on the same UART | GNSS Application Note; Windows page |
| GNSS antenna | on-board **IPEX1** connector (item ㉑) | Product Overview |
| Module GNSS pins | `GNSS_RXD`, `GNSS_TXD`, `GNSS_PWRCTL`, `1PPS`, `GNSS_ANT` (module-internal) | V1/V2 schematic (A7670E net list) |

### GNSS AT commands — VERIFIED

Confirmed in the **`A76XX_Series_AT_Command_Manual_V1.09.pdf`**
(Waveshare states *"The AT commands for A7600 and A7670 are compatible"*),
in the **`A76XX_Series_GNSS_Application_Note_V1.03.pdf`**, and on the
product's own **Working with Windows** page:

| Command | Purpose | Verified in |
|---|---|---|
| `AT+CGNSSPWR=1` | power on GNSS | AT manual, GNSS App Note §5.1, Windows page, V2 example |
| `AT+CGPSINFO` | get GPS fix (lat/N/long/E/date/time/alt/speed/course) | AT manual, GNSS App Note §5.2, Windows page |
| `AT+CGNSSINFO` | get multi-constellation fix (mode, GPS/GLONASS/BDS SVs, lat/long, DOP) | AT manual, GNSS App Note §5.3 |
| `AT+CGNSSPORTSWITCH=<a>,<b>` | route NMEA to USB/UART | AT manual, GNSS App Note §5.3 |
| `AT+CGNSSTST=1` | enable GNSS/NMEA output | AT manual, Windows page, V2 example |
| `AT+CGPSCOLD` / `AT+CGPSHOT` / `AT+CGPSWARM` | cold/hot/warm start | GNSS App Note §5.1 |

Sources:
- AT manual: <https://files.waveshare.com/wiki/A7670E-Cat-1-GNSS-HAT/A76XX_Series_AT_Command_Manual_V1.09.pdf>
- GNSS App Note: <https://files.waveshare.com/wiki/A7670E-Cat-1-GNSS-HAT/A76XX_Series_GNSS_Application_Note_V1.03.pdf>
- Windows page: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/Windows>

> **Design choice.** To keep the AT channel clean, this diagnostic powers GNSS
> on with `AT+CGNSSPWR=1` and reads the fix with `AT+CGPSINFO`
> (`AT+CGNSSINFO` as a bonus). It does **not** enable raw NMEA streaming
> (`AT+CGNSSTST` / `AT+CGNSSPORTSWITCH`), which would interleave NMEA with AT
> responses and corrupt parsing.

### GNSS field units — VERIFIED

The `AT+CGPSINFO` payload carries three optional measurements whose units were
confirmed in the official SIMCom documents (A76XX Series GNSS Application Note
V1.03, §5.2, p.16-17; A76XX Series AT Command Manual V1.09, §24.2.11 / §24.2.12):

| Field | Documented meaning | Unit |
|---|---|---|
| `<alt>` | MSL altitude | **metres** (may be negative) |
| `<speed>` | Speed Over Ground | **knots** — converted to km/h as `km/h = knots × 1.852` |
| `<course>` | Course Over Ground | degrees (**no numeric range is published**) |

> **Implementation note.** `parsers::parseCgpsInfo` converts the documented
> knots to km/h and keeps a separate validity flag per optional field, so an
> absent or broken measurement is reported as *unknown* instead of a fabricated
> 0 (a genuine 0 is still shown as 0). Because the manual publishes no numeric
> range for `<course>`, no arbitrary range is enforced — only finiteness.

### 5.1 GNSS bounded wait time

`GNSS_FIX_ATTEMPTS x GNSS_FIX_INTERVAL_MS` alone (8 x 6 s = 48 s) is **not** the
real bound: every poll is itself an AT command with its own timeout and retry,
and each command first has to acquire a quiet line. The honest worst case is:

| Stage | Arithmetic | Bound |
|---|---|---|
| `AT+CGNSSPWR=1` power-on | `AT_TIMEOUT_POWER_MS` (15 s) x (1 + 1 retry) | 30 s |
| one `AT+CGPSINFO` poll (query) | `AT_TIMEOUT_CMD_MS` (5 s) x (1 + 1 retry) | 10 s |
| the pause between polls | `GNSS_FIX_INTERVAL_MS` | 6 s |
| 8 polls | 8 x (10 s + 6 s) | 128 s |
| optional `AT+CGNSSINFO` | `AT_TIMEOUT_CMD_MS` x (1 + 1 retry) | 10 s |
| quiet-line guards | `AT_LINE_SILENCE_MAX_MS` (3 s) x worst case | ~6 s |
| **total** | | **~174 s ≈ 3 minutes** |

Notes:

* A poll stops early the moment a validated fix is parsed, so the **typical**
  case is far shorter (usually one or two polls once the sky view is good).
* If the line cannot be silenced at all, the client stops immediately with a
  `BusyLine` error instead of waiting out the full budget.
* Empty (`+CGPSINFO: ,,,,,,,,`), incomplete or corrupt fields are **not** a fix
  and never produce a `[PASS]`.
* A rejected/errored `AT+CGNSSPWR=1` is reported as **`[UNKNOWN]`**, explicitly
  *not* as "GNSS unsupported": the command may simply be unsupported by that
  firmware build, or the module may have been busy.

---

## 6. Other verified (not used by this diagnostic)

| Item | Value | Source |
|---|---|---|
| RGB LED | WS2812B on **GPIO38** | Arduino page; V1 `RGB.ino` (`Adafruit_NeoPixel strip(1, 38, ...)`) |
| Battery gauge | **MAX17048** @ `0x36`; V1 `Wire.begin(3, 2)`, V2 `Wire.begin(15, 16)` | Arduino page; V1 `bat.ino`; V2 GNSS example |
| TF card (SDMMC) | CLK `5`, CMD `4`, DATA `6`, CD `46` (per Arduino page) | Arduino page |
| Camera pins | V1/V2 differ (see Arduino page table) | Arduino page |
| Flash | 16 MB (V1 `W25Q128JVSIQ`, V2 `PY25Q128HA`) | V1/V2 schematic |

---

## 7. Unverified / missing information

The following are **not** verified and are therefore **not used/enabled**:

1. **Software modem-power GPIO** — sources disagree (`GPIO33` vs `GPIO22` vs
   `GPIO21`). Power control is left to the "4G" DIP switch. See §3.2.
2. **Board revision of the physical unit** — cannot be detected in software;
   must be read from the "V2.0" silkscreen on the back. Not needed for this
   diagnostic (UART pins are identical on V1 and V2).
3. **Exact A7670E firmware build** — `AT+CGMR` output is only known after
   running on real hardware. `AT+CGNSSINFO` in particular may be unsupported on
   some builds; the firmware tolerates that (it is optional).
4. **`AT+SIMCOMATI`** — used by Waveshare examples but **not found** in the
   A76XX AT manual; not used by this firmware.
5. **Hardware testing** — no physical board was available. Everything here is
   static verification + a **successful compile**; on-device behaviour was
   never observed. See §8.
6. **16 MB flash vs. the "N8 / 8 MB" profile printed by the build** — the
   partition layout and the actual use of the full 16 MB are not yet confirmed.
   See §8.1.

---

## 8. Build verification status

**Status: COMPILES — `[SUCCESS]`. Hardware test: NOT PERFORMED.**

`pio` is **not** on `PATH`, so the extension-provided PlatformIO Core is used
and the project is built for the device environment in
[`platformio.ini`](../platformio.ini):

- Command and result (tail of the build output, this revision):
  ```
  "%USERPROFILE%\.platformio\penv\Scripts\platformio.exe" run -e esp32-s3-a7670e-4g

  PLATFORM: Espressif 32 (7.1.3) > Espressif ESP32-S3-DevKitC-1-N8 (8 MB QD, No PSRAM)
  HARDWARE: ESP32S3 240MHz, 320KB RAM, 8MB Flash
  ...
  RAM:   [=         ]   5.7% (used 18544 bytes from 327680 bytes)
  Flash: [=         ]   9.1% (used 304885 bytes from 3342336 bytes)
  Building .pio\build\esp32-s3-a7670e-4g\firmware.bin
  ========================= [SUCCESS] Took 65.48 seconds =========================
  ```
- Platform: Espressif 32 `7.1.3`; framework
  `framework-arduinoespressif32 @ 4.20017.260907+sha.dcc1105b`
- Artifacts: `.pio/build/esp32-s3-a7670e-4g/firmware.elf`, `firmware.bin`

Everything above is a **compile only**. No board was attached during this
revision, nothing was flashed and no device behaviour was observed.

One compile error was found and fixed before this successful build: a missing
closing parenthesis in `printEnvironment()` in `src/main.cpp`
(`Serial.println(F("  Scope      : diagnostics only (no tracking / HTTP / relay).");`
→ `... relay)."));`). **No pin, baud, timeout, AT command or diagnostic-scope
change was made**, and the firmware was **not uploaded** to a device.

**Not verified on hardware.** No physical board was available, so no
"works on device" claim is made. Use
[`device-test-checklist.md`](device-test-checklist.md) on real hardware.

### 8.1 Open item — 16 MB flash setting vs. the 8 MB profile in the build log

[`platformio.ini`](../platformio.ini) sets `board_build.flash_size = 16MB`
(the part fitted on both revisions is 16 MB, see §6), but the successful build
still reports the **base board manifest** profile:

```
PLATFORM: Espressif 32 (7.1.3) > Espressif ESP32-S3-DevKitC-1-N8 (8 MB QD, No PSRAM)
HARDWARE: ESP32S3 240MHz, 320KB RAM, 8MB Flash
...
Flash: [=         ]   8.2% (used 272913 bytes from 3342336 bytes)
```

Interpretation: `board_build.flash_size` writes the flash size into the image /
`esptool` parameters, but the **board manifest** (`esp32-s3-devkitc-1`, profile
"N8" / 8 MB QD) and the **default partition table** still define the reported
profile and the `app` partition size (`3342336` bytes ≈ 3.19 MB). The extra
flash is therefore not laid out yet.

**Status: CHECK PENDING ON HARDWARE.** To be resolved later (for example with an
explicit partition table and/or `board_upload.flash_size`) and confirmed on a
real device — does the image actually use the full 16 MB? **Deliberately left
unchanged in this release: no hardware setting was modified.**

---

### 8.2 Hardware-free host tests

A second PlatformIO environment, `[env:native]`, compiles **only** the two
Arduino-free translation units (`src/at_client.cpp` and `src/parsers.cpp`)
against a scripted in-memory byte stream and a simulated clock, and runs the
Unity suites in `test/`. No board, no modem and no serial port is involved, so
these results are reproducible on a plain PC.

- Host toolchain: PlatformIO package `platformio/toolchain-gccmingw32`
  (`toolchain-gccmingw32@1.50100.0`) — the machine has no compiler on `PATH`,
  so that package's `bin` directory is prepended to `PATH` for the run only.
- Harness: `platformio/toolchain-*` is untouched for the device build; the
  device environment and its flash settings are **not** affected by `[env:native]`.
- Command:
  ```
  set "PATH=%USERPROFILE%\.platformio\packages\toolchain-gccmingw32\bin;%PATH%"
  "%USERPROFILE%\.platformio\penv\Scripts\platformio.exe" test -e native
  ```
- Result:
  ```
  Environment    Test            Status    Duration
  -------------  --------------  --------  ------------
  native         test_at_client  PASSED    00:00:01.329
  native         test_parsers    PASSED    00:00:01.170
  ================= 140 test cases: 140 succeeded in 00:00:02.498 ================
  ```

Coverage of the review findings:

| Review finding | Covering test(s) |
|---|---|
| A permanently streaming line must still time out | `test_timeout_is_enforced_while_data_streams_continuously` |
| Over-long line / response is an error, never a success | `test_over_long_line_is_an_error_and_not_success`, `test_over_long_response_is_an_error_and_not_success` |
| The exchange ends at the first terminal result | `test_terminal_result_is_not_extended_by_trailing_data`, `test_terminal_error_is_reported_as_modem_error` |
| `uint8_t` retry overflow cannot loop forever | `test_retry_count_255_cannot_loop_forever`, `test_retry_count_is_bounded_by_the_cap` |
| Late/stale response is never credited to a new command | `test_stale_answer_is_drained_before_the_new_command`, `test_late_ok_is_not_counted_as_the_new_command_success` |
| If silence cannot be proven, stop with an error | `test_busy_line_stops_with_error_and_sends_nothing`, `test_busy_line_does_not_retry`, `test_begin_is_bounded_even_on_a_noisy_line` |
| GNSS valid / invalid / empty / missing data | 13 `test_gnss_*` tests |
| Registration parsed field by field, numerically | 9 `test_registration_*` tests |
| `CSQ 99` = signal unknown | `test_csq_99_means_unknown_not_disconnected` |
| IMEI: exactly 15 digits, masking, redaction | `test_imei_*`, `test_mask_*`, `test_redaction_*` |
| Packet data: attach/PDP/activation parsed, APN & IP not retained | `test_cgatt_*`, `test_cgdcont_*`, `test_cgact_*`, `test_cnact_*` |
| APN value / IP masking and IPv4 redaction | `test_mask_apn_*`, `test_mask_ip_*`, `test_redact_ip_addresses_*` |
| HTTP `+HTTPACTION` URC parsed (status/length, status 0, malformed) | `test_httpaction_*` |
| Bounded unsolicited wait for the HTTP URC (`waitForLine`) | `test_wait_for_line_*` |

> These are **host** tests of the parsing and robustness rules. They do **not**
> prove that the board works; that still requires the checklist below.

---

## 9. ADXL345 (HW-614) sensor-test pins — PARTIALLY VERIFIED (2026-10-14)

The independent sensor test (`esp32-s3-a7670e-4g-adxl345`) needs an I2C bus and
one interrupt input. The prepared mapping is:

| Signal | Pin | Evidence status |
|---|---|---|
| I2C SDA | **GPIO7** | **camera-connector line** per the official Arduino-page camera table. Usable here ONLY because no camera is used/fitted |
| I2C SCL | **GPIO8** | **camera-connector line** likewise |
| INT1 input | **GPIO9** | **camera-connector line** likewise |

**CHANGE (2026-10-14).** The mapping was moved to **SDA = GPIO7, SCL = GPIO8,
INT1 = GPIO9**. The previous mapping (SDA = GPIO1, SCL = GPIO7, INT1 = GPIO8) is
withdrawn: **GPIO1 is EXCLUDED** because it may be wired to the on-board
**battery-ADC / voltage-divider sense net** on this board revision. That role is
**not verified** offline, so driving I2C on GPIO1 could disturb an analogue
measurement; it is therefore **not used**.

**CONDITION: THE CAMERA IS NOT USED.** In the official Arduino-page camera table
GPIO7, GPIO8 and GPIO9 are **camera-connector lines**. They are used here ONLY
because this setup has **no camera module fitted** and the **"CAM" DIP switch is
OFF**: nothing else drives them, and the sensor test puts only its own
open-drain I2C / input function on them (SDA/SCL/INT1). A **FITTED camera WOULD
drive them**, so **this mapping must move before a camera is ever attached**.

**Suitability for the current setup (camera and TF card unused):**
* the sensor test never touches the camera connector, the TF card or their
  drivers, and it puts only its own SDA/SCL/INT1 functions on these pins
  (open-drain I2C + an input) -- so nothing else drives them;
* a FITTED camera module would drive GPIO7/GPIO8/GPIO9 -> this mapping must move
  before a camera is ever attached;
* the board revision cannot be read in software: the camera pin table differs
  between V1 and V2 and is not reproduced offline, so the revision of THIS unit
  (the "V2.0" silkscreen on the back) must be confirmed by hand. **That is the
  missing evidence** for the camera-connector lines.

Rejected candidates (evidence, not preference):

| Candidate | Verdict | Evidence |
|---|---|---|
| GPIO1 | **EXCLUDED** | may be wired to the on-board **battery-ADC / voltage-divider sense net** (role NOT verified offline); using it could disturb an analogue measurement |
| GPIO2 | **REJECTED** | §6: the on-board MAX17048 battery gauge uses `Wire.begin(3, 2)` on **V1** — GPIO2 is the gauge's SCL there |
| GPIO21 | **REJECTED** | §3.2: official sources disagree about the modem power pin and the V2 Arduino example drives **pin 21**; using it could fight the modem power net |
| GPIO3 / GPIO15 / GPIO16 | excluded | the same gauge uses GPIO3 (V1 SDA) and GPIO15/16 (V2) |

Other pins excluded before the choice (all documented in this file):
GPIO17/18 = modem UART (§2); GPIO19/20 = ESP32 native USB routed to the modem
mux (§4); GPIO4/5/6/46 = TF card SDMMC (§6); GPIO22/33 = the other unverified
modem-power candidates (§3.2); GPIO38 = on-board WS2812B RGB LED (§6);
GPIO43/44 = UART0 to the on-board CH343 console (§4). GPIO26..32 (SPI flash) and
GPIO33..37 (octal PSRAM, if fitted) are reserved by the CHIP and GPIO0/GPIO45
are the ESP32-S3 strapping pins, so they are excluded as well.

**OPEN ITEMS (explicitly NOT resolved):**
1. the camera-connector pin table (V1 vs V2) is not available offline: GPIO7/8/9
   are camera-connector lines and their exact function must be read from that
   table for THIS unit's revision;
2. the HW-614 module's supply arrangement and its I2C pull-ups are unverified;
3. whether the HW-614 module breaks out **CS** and **SDO** is unverified (below).

### 9.1 HW-614 connection list — CHIP datasheet vs. MODULE documentation

These are two different documents and must not be mixed:

* the **ADXL345 CHIP datasheet** (Analog Devices) describes the CHIP pins:
  I2C mode requires **CS tied HIGH** (the SPI interface is selected when CS is
  low), and the 7-bit I2C address is **0x53 when SDO is low** and **0x1D when
  SDO is high**;
* the **HW-614 MODULE documentation** is a DIFFERENT vendor's breakout board: it
  decides which of those pins are exposed, and whether CS/SDO and the pull-ups
  are already wired on the module. **That documentation has NOT been checked
  here**, so the module's internal wiring is unknown to this project.

Consequence for the wiring list (this CORRECTS the earlier "exactly five wires"
claim, which silently assumed the module's internals):

| Item | Needed? |
|---|---|
| VCC + GND + SDA + SCL | **yes** -- the minimum for a read-only I2C test (4 wires) |
| INT1 | **yes for the interrupt test** (5 wires total) |
| **CS** | required for I2C **on the CHIP** (must be HIGH). If the module already ties it high, no wire is needed; if it is broken out, it must be tied high -> **+1 wire** |
| **SDO** | decides the address (0x53 = low / 0x1D = high). If the module already ties it, no wire is needed; if it is broken out and left floating the address is **undefined** -> tie it (**+1 wire**). The firmware probes BOTH addresses, so either choice works -- but it must be deliberate |

So the honest statement is: **at least 4 wires, 5 with INT1, and up to 7** if the
module breaks CS and SDO out without tying them. Which of these applies to the
HW-614 **must be read from that module's own documentation**, and the jumpers
(or the lack of them) verified on the part in hand.

**PULL-UPS — NOT ASSERTED (2026-10-14).** Whether the HW-614 module already
carries the I2C **pull-up resistors** is **NOT verified here**, and this project
therefore makes **NO claim that an EXTERNAL pull-up resistor is required** (nor
that it is not). The pull-up arrangement **must be read from the HW-614 module
documentation and measured on the actual part** before any pull-up decision.

**Supply (VS / 3V3 / 5V) and the I2C pull-ups are NOT determined here.** This
firmware makes no assumption about them: it only drives the open-drain I2C pins
and reads INT1 as an input. The rail choice and the pull-up arrangement must come
from the HW-614 module documentation and a measurement on the actual part --
they are deliberately NOT specified in this document.

## 10. Official source index

**Documentation pages**
- Overview: <https://docs.waveshare.com/ESP32-S3-A7670E-4G>
- Working with Windows: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/Windows>
- Working with Arduino: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/Arduino>
- Working with ESP-IDF: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/ESP-IDF>
- Portable WiFi firmware: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/Firmware>
- Resources & documents: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/Resources-And-Documents>
- FAQ: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/FAQ>
- Technical support: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/Technical-Support>
- Product page: <https://www.waveshare.com/product/esp32-s3-a7670e-4g.htm>

**Hardware / schematic**
- Schematic (V1): <https://files.waveshare.com/wiki/ESP32-S3-A7670E-4G/ESP32-S3-A-SIM7670X-4G.pdf>
- Schematic (V2): <https://files.waveshare.com/wiki/ESP32-S3-A-SIM7670X-4G-HAT/ESP32-S3-A-SIM7670X-4G-V2.pdf>
- 3D model: <https://files.waveshare.com/wiki/ESP32-S3-A-SIM7670X-4G-HAT/3D/esp32-s3-a-sim7670x-4g-pcba.zip>

**Example code**
- Example V1: <https://files.waveshare.com/wiki/ESP32-S3-A7670E-4G/ESP32-S3-A-SIM7670X_4G.zip>
- Example V2: <https://files.waveshare.com/wiki/ESP32-S3-A-SIM7670X-4G-HAT/Demo/ESP32-S3-A-SIM7670X-4G-V2.zip>
- Hard-serial examples (call/SMS/GPS): <https://files.waveshare.com/wiki/ESP32-S3-A7670E-4G/code/Hard-serial-esp32-7670.zip>
- Network check sketch: <https://files.waveshare.com/wiki/ESP32-S3-A7670E-4G/code/X7670_Network.ino>

**Manuals / datasheets**
- A76XX Series AT Command Manual V1.09: <https://files.waveshare.com/wiki/A7670E-Cat-1-GNSS-HAT/A76XX_Series_AT_Command_Manual_V1.09.pdf>
- A76XX Series GNSS Application Note V1.03: <https://files.waveshare.com/wiki/A7670E-Cat-1-GNSS-HAT/A76XX_Series_GNSS_Application_Note_V1.03.pdf>
- A7672X/A7670X Hardware Design V1.03: <https://files.waveshare.com/wiki/A7670E-Cat-1-GNSS-HAT/A7672X_A7670X_Series_Hardware_Design_V1.03.pdf>
- ESP32-S3 datasheet: <https://documentation.espressif.com/esp32-s3_datasheet_en.pdf>
- Assembly guide: <https://files.waveshare.com/wiki/ESP32-S3-A7670E-4G/manual/ESP32-7670-%E7%BB%84%E8%A3%85.pdf>
