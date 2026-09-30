# Device Test Checklist — ESP32-S3-A7670E-4G diagnostics

> **Status: NOT YET PERFORMED ON HARDWARE.** No physical board was available
> when this release was prepared. The firmware **does compile** (PlatformIO
> `pio run` → `[SUCCESS]`, see
> [`hardware-verification.md`](hardware-verification.md#8-build-verification-status)),
> but it was **never flashed or tested**. Use this checklist on real hardware
> and fill in the results column.

The firmware under test prints a single, bounded diagnostic run after every
boot. It never loops forever and never waits indefinitely.

---

## 0. Prerequisites

- [ ] Waveshare ESP32-S3-A7670E-4G board
- [ ] USB-C cable (data-capable) and a stable USB power source
- [ ] LTE antenna connected
- [ ] GNSS antenna connected to the **IPEX1 GNSS connector**
- [ ] An activated **data** SIM card (a phone SIM known to work for data is the
      best first test; some IoT SIMs have restrictions)
- [x] PlatformIO installed and the project **compiled** (`pio run` → `[SUCCESS]`)
- [ ] Firmware **uploaded** to the board (see `README.md`)

## 1. Board preparation

- [ ] Read the silkscreen on the back and note the revision (`V2.0` or older):
      **Revision = __________**
- [ ] Insert the SIM card **with the power off**
- [ ] Set the DIP switches (functions per official FAQ):
  - [ ] **4G = ON** (module power)
  - [ ] USB = any (the diagnostic uses the UART, not the modem USB)
  - [ ] CAM = OFF (not used)
- [ ] Connect LTE antenna and GNSS antenna
- [ ] Connect USB-C

### LED sanity check (from the official "Working with Windows" page)
- [ ] PWR LED lights up
- [ ] After ~3–5 s the NET LED turns steady ON (module start-up complete)
- [ ] The NET LED then starts blinking while the module searches for the network

---

## 2. Build & flash

- [x] `pio run` → builds without errors — **verified** (`[SUCCESS]`, see
      [`hardware-verification.md`](hardware-verification.md#8-build-verification-status))
- [ ] `pio run --target upload` (add `--upload-port COMx` if needed)
- [ ] Open the monitor: `pio device monitor -b 115200`
- [ ] (If flashing fails: hold **BOOT**, press **RESET**, release **RESET**,
      then release **BOOT** to force download mode)

> **Open item to check while flashing.** `platformio.ini` requests a **16 MB**
> flash, but the build profile printed is
> `Espressif ESP32-S3-DevKitC-1-N8 (8 MB QD, No PSRAM)` / `8MB Flash` (see §8.1
> of [`hardware-verification.md`](hardware-verification.md)). Confirm on the
> device whether the image really uses the full 16 MB. **No hardware setting is
> changed in this release.**

---

## 3. What to record from the serial log

Copy the summary block and fill in the values:

| # | Check | Expected | Observed | Pass? |
|---|---|---|---|---|
| 1 | **Modem AT** (`AT`) | `OK` within a few attempts | | |
| 2 | **Modem info** (`ATI`, `AT+CGMI`, `AT+CGMM`, `AT+CGMR`) | model + firmware revision printed | | |
| 3 | **IMEI** (`AT+CGSN`) | 15 digits, **masked** in the log | | |
| 4 | **SIM** (`AT+CPIN?`) | `READY` (or a clear "PIN required" notice) | | |
| 5 | **Registration** (`AT+CREG?`, `AT+CGREG?`, `AT+CEREG?`) | `registered …` | | |
| 6 | **Operator** (`AT+COPS?`) | operator name/ID printed | | |
| 7 | **Signal** (`AT+CSQ`) | RSSI 0–31 → dBm printed | | |
| 8 | **GNSS supported** (`AT+CGNSSPWR=1`) | `+CGNSSPWR: READY!` | | |
| 9 | **GNSS fix** (`AT+CGPSINFO`) | coordinates after outdoor wait | | |

Recorded values:

```
ATI / CGMR (firmware) : ______________________________________________
IMEI (masked)         : ______________________________________________
SIM state             : ______________________________________________
CREG / CGREG / CEREG  : ______________________________________________
COPS                  : ______________________________________________
CSQ (RSSI / dBm)      : ______________________________________________
GNSS supported        : ______________________________________________
GNSS fix              : ______________________________________________
Overall               : PASS / FAIL
```

---

## 4. Acceptance criteria for this release

- [ ] Section 1 (AT link) passes — the modem answers `AT` with `OK`
- [ ] Modem model and firmware revision are printed
- [ ] IMEI is read **only** via `AT+CGSN` and is **masked** in the log
- [ ] Neither the firmware nor the operator writes/changes the IMEI
- [ ] SIM status is reported; if a PIN is required, the firmware says so and
      **does not attempt any PIN**
- [ ] Registration status and signal level are reported
- [ ] GNSS is powered on **only if** the module accepts `AT+CGNSSPWR=1`;
      fix status is reported (or a clear "no fix" explanation)
- [ ] The run always terminates (no infinite wait); total runtime is bounded

---

## 5. Troubleshooting (from official sources)

| Symptom | Likely cause / action |
|---|---|
| No answer to `AT` | "4G" DIP switch OFF → set ON and repower; check power and antennas |
| No COM port / flashing fails | Install the **CH343** driver; use BOOT+RESET download mode; prefer a USB 3.0 port/hub |
| `+CPIN: SIM PIN` | Unlock the SIM on a phone/PC, or remove the PIN with the carrier. The firmware will not try a PIN. |
| `+CME ERROR: 10` | SIM not inserted / not detected |
| Not registered, keeps searching | Poor coverage, or an IoT SIM with restrictions — test with a phone data SIM |
| GNSS: no fix | Connect the GNSS antenna; test outdoors or near a window; first fix can take ~1 minute |
| GNSS: `AT+CGNSSPWR` rejected | This module/firmware build may not expose the command — expect this to be reported as "not supported" |

---

## 6. Out of scope (by design — do not expect these)

- IMEI writing / cloning (`AT+SIMEI` is never used)
- Free-form interactive AT console
- HTTP / Traccar upload
- Relay control / engine cut-off
- Cloud/API keys, passwords or SIM PINs stored in source
