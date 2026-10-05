# Device Test Checklist — ESP32-S3-A7670E-4G diagnostics

> **Status: PERFORMED ON HARDWARE (2026-10-05, COM3).** The firmware was flashed
> and run on a real Waveshare ESP32-S3-A7670E-4G board. Modem, SIM, network and
> the GNSS power/port/NMEA path all worked; GNSS saw GGA/GSV/RMC with 17
> satellites in view but **no fix within the 600 s bounded search** in an
> office/near-window setting. An **open-sky fix test is still pending**. The
> firmware **does compile** (PlatformIO `pio run` → `[SUCCESS]`) and
> **106 hardware-free host tests pass** (`pio test -e native`). The recorded
> values are in §7 "Real hardware result (2026-10-05)" below.

The firmware under test prints a single, bounded diagnostic run after every
boot. Every exchange is bounded in **time** and in **bytes**, so it never loops
forever and never waits indefinitely. The whole GNSS section has a worst case
of about **3 minutes** (full arithmetic in §5.1 of
[`hardware-verification.md`](hardware-verification.md#51-gnss-bounded-wait-time)).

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
- [x] `pio test -e native` → 106/106 hardware-free host tests pass — **verified**
      (see [`hardware-verification.md`](hardware-verification.md#82-hardware-free-host-tests))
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
| 5 | **Registration** (`AT+CREG?`, `AT+CGREG?`, `AT+CEREG?`) | a decoded `stat=` per domain; `registered …` only for `stat` 1 or 5. A query that answers but reports no numeric status is a **query** success, not a registration | | |
| 6 | **Operator** (`AT+COPS?`) | operator text printed, or `[SKIP]` when not reported | | |
| 7 | **Signal** (`AT+CSQ`) | RSSI 0–31 → dBm printed; `RSSI 99` is shown as **"signal unknown"** (never as "not attached") | | |
| 8 | **GNSS power** (`AT+CGNSSPWR=1`) | `+CGNSSPWR: READY!`. A rejected/errored command shows `[UNKNOWN]` and must **not** be read as "GNSS unsupported" | | |
| 9 | **GNSS fix** (`AT+CGPSINFO`) | validated coordinates (N/S/E/W + degree/minute ranges), or an explicit "no fix" / "malformed data" reason | | |

> Summary legend: `[PASS]` verified, `[FAIL]` verified failure, `[SKIP]` not
> measured, `[UNKNOWN]` measured but inconclusive. A `[SKIP]`/`[UNKNOWN]` line
> is **not** a pass.

Recorded values:

```
ATI / CGMR (firmware) : ______________________________________________
IMEI (masked)         : ______________________________________________
SIM state             : ______________________________________________
CREG  (CS)  stat      : ______________________________________________
CGREG (PS)  stat      : ______________________________________________
CEREG (EPS) stat      : ______________________________________________
COPS                  : ______________________________________________
CSQ (RSSI / dBm)      : ______________________________________________
GNSS power result     : PASS / FAIL / SKIP / UNKNOWN  (_________________)
GNSS fix result       : PASS / FAIL / SKIP / UNKNOWN  (_________________)
GNSS lat / lon        : ______________________________________________
Overall               : PASS / FAIL
```

Reminder while recording: an unanswered or inconclusive check stays
`SKIP`/`UNKNOWN` — do not upgrade it to a pass.

---

## 4. Acceptance criteria for this release

- [ ] Section 1 (AT link) passes — the modem answers `AT` with `OK`
- [ ] Modem model and firmware revision are printed
- [ ] IMEI is read **only** via `AT+CGSN` and is **masked** in the log
- [ ] No raw IMEI appears anywhere in the log (not in `ATI`, not in an error
      dump, not on a failed `AT+CGSN`)
- [ ] Neither the firmware nor the operator writes/changes the IMEI
- [ ] SIM status is reported; if a PIN is required, the firmware says so and
      **does not attempt any PIN**
- [ ] A decoded `stat=` is printed for each of CREG/CGREG/CEREG that answered
- [ ] The registration result in the summary matches the decoded `stat=`
      (query success must not be reported as being registered)
- [ ] Signal level is reported; `RSSI 99` shows as "signal unknown" and is
      **not** turned into a "not attached" verdict
- [ ] GNSS is powered on **only if** the module accepts `AT+CGNSSPWR=1`; a
      command error is shown as `[UNKNOWN]`, not as "unsupported"
- [ ] A GNSS fix is only claimed when the `+CGPSINFO` fields validate;
      empty/malformed data shows as no fix
- [ ] The run always terminates (no infinite wait); total runtime is bounded
      (GNSS worst case ≈ 3 minutes, see §5.1 of `hardware-verification.md`)

---

## 5. Troubleshooting (from official sources)

| Symptom | Likely cause / action |
|---|---|
| No answer to `AT` | "4G" DIP switch OFF → set ON and repower; check power and antennas |
| No COM port / flashing fails | Install the **CH343** driver; use BOOT+RESET download mode; prefer a USB 3.0 port/hub |
| `+CPIN: SIM PIN` | Unlock the SIM on a phone/PC, or remove the PIN with the carrier. The firmware will not try a PIN. |
| `+CME ERROR: 10` | SIM not inserted / not detected |
| Not registered, keeps searching | Poor coverage, or an IoT SIM with restrictions — test with a phone data SIM |
| `[SKIP]`/`[UNKNOWN]` in the summary | That check was not measured or was inconclusive. Compare the detail lines above it; it is **not** a silent pass. |
| `RSSI 99` | Signal level unknown to the modem. Look at the CREG/CGREG/CEREG `stat=` values instead — 99 alone says nothing about attachment. |
| GNSS: no fix | Connect the GNSS antenna; test outdoors or near a window; first fix can take ~1 minute (the whole section is bounded to ≈3 minutes) |
| GNSS: "malformed data" | The `+CGPSINFO` answer failed field/range validation. It is deliberately **not** reported as a fix; re-check the module/firmware build. |
| GNSS: `AT+CGNSSPWR` errored | Reported as `[UNKNOWN]`, **not** "unsupported": either the command is missing from this firmware build, or the module was busy/not ready. |
| `line not quiet` / `BusyLine` | The modem never stopped sending, so the client refused to run a command it could not attribute. Repower and retry. |

---

## 6. Out of scope (by design — do not expect these)

- IMEI writing / cloning (`AT+SIMEI` is never used)
- Free-form interactive AT console
- HTTP / Traccar upload
- Relay control / engine cut-off
- Cloud/API keys, passwords or SIM PINs stored in source

---

## 7. Real hardware result (2026-10-05, COM3)

First **real hardware** run of this firmware (flashed to a Waveshare
ESP32-S3-A7670E-4G over COM3).

| Check | Observed | Pass? |
|---|---|---|
| Modem AT link (`AT`) | answered `OK` | PASS |
| Modem / firmware info | printed | PASS |
| IMEI (`AT+CGSN`) | read, **masked** in the log | PASS |
| SIM (`AT+CPIN?`) | `READY`, no PIN | PASS |
| Network registration | registered (CREG/CGREG/CEREG) | PASS |
| Operator (`AT+COPS?`) | `28602` | PASS |
| Signal (`AT+CSQ`) | ≈ **−63 dBm** | PASS |
| GNSS power (`AT+CGNSSPWR?`) | ON (`+CGNSSPWR: 1,0,1,0` — first field = 1) | PASS |
| GNSS NMEA port (`AT+CGNSSPORTSWITCH=0,1`) | accepted | PASS |
| NMEA stream (`AT+CGNSSTST`) | started and stopped cleanly | PASS |
| NMEA sentences | **GGA, GSV and RMC** all seen | PASS |
| Satellites | **17 in view, 0 used** for a fix | — |
| GNSS fix | **no fix within the 600 s bounded search** (office / near window) | UNKNOWN (not a FAIL) |
| Open-sky fix test | **pending** | — |

Recorded values:

```
SIM state             : READY
Network               : registered
Operator (COPS)       : 28602
CSQ (RSSI / dBm)      : ~ -63 dBm
GNSS power            : ON  (+CGNSSPWR: 1,0,1,0)
GNSS port / NMEA      : OK (GGA/GSV/RMC seen)
Satellites            : 17 in view, 0 used
GNSS fix              : none in 600 s (office/window)
Open-sky test         : pending
```

Interpretation: the GNSS **power, port-routing and NMEA** paths all work
(sentences flow and satellites are visible), so this is a **satellite-signal /
visibility** situation, not a query or firmware-support problem. The bounded
search correctly returned **UNKNOWN** (no fix) instead of a false PASS. Re-run
the firmware outdoors with a clear sky view to obtain a real fix.
