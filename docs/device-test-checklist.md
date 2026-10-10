# Device Test Checklist — ESP32-S3-A7670E-4G diagnostics

> **Status: PERFORMED ON HARDWARE (2026-10-05, COM3; near-window fix test
> 2026-10-06, COM5).** The firmware was flashed and run on a real Waveshare
> ESP32-S3-A7670E-4G board. Modem, SIM, network, the GNSS power/port/NMEA path,
> the read-only packet-data stage and the bounded HTTP transport check all
> worked. The 2026-10-05 office/near-window run saw GGA/GSV/RMC with 17
> satellites in view but no fix inside the 600 s bounded search; the 2026-10-06
> near-window run produced a **validated GNSS fix** (`AT+CGPSINFO`) with **25
> satellites in view** (GPS 15, GLONASS 9, Galileo 1), **10 used** and **16
> unique satellites with signal** (C/N0 max/avg 42/33 dBHz). The firmware **does
> compile** (PlatformIO `pio run` → `[SUCCESS]`) and **183 hardware-free host
> tests pass** (`pio test -e native`). The recorded values are in §7-§10 below.

## HTTPS / TLS diagnostics and the USB UTC time feed (2026-10-08)

> **Status: PREPARED, NOT YET FLASHED OR TESTED ON HARDWARE.** The items below
> are the exact evidence recorded, kept deliberately narrow.

- [x] **Real HTTPS attempt on the device:** the single `GET` returned
      `+HTTPACTION` **715**, length 0. Per the official A76XX AT manual
      (§16.3.2) 715 = **"Handshake failed"** → a **TLS handshake failure**.
      This is NOT an "unexpected HTTP status" and must NOT be reported as an
      HTTPS pass.
- [x] **Context 0 read (read-only):** sslversion=4, **authmode=0 (no
      verification)**, ignorelocaltime=1, negotiatetime=300, **no CA**,
      **SNI=0**; modem clock **70/01/01,00:53:40+00** (unset); stored
      certificates: 0.
- [x] **GNSS time attempt:** the GNSS readiness/time could **not** be verified
      within **120 s** (no valid UTC date/time arrived).
- [x] **Latest firmware (not yet on hardware):** a bounded **USB-console** time
      feed — the firmware prints **`TIME_REQUEST`** and accepts exactly one
      **`TIME:<epoch>`** line **only from the ESP32 USB console** (never the
      modem UART, never an AT command). Input length/format/wait are bounded; the
      received epoch sets `AT+CCLK` and is re-read and **verified to be close**;
      then the existing **context 1** (TLS1.2 + CA + SNI + server auth) path runs
      a single HTTPS `GET`. **GNSS readiness is not required**; no date is
      embedded; no Wi-Fi/NTP.
- [x] **Root CA:** the live chain of `motosiklet-takip.duckdns.org` was
      inspected — the trust anchor is **ISRG Root X2** (**NOT** ISRG Root X1),
      fetched from the official Let's Encrypt source (790 bytes, embedded).
- [x] **Checks run today:** `pio test -e native` → **211/211 PASSED**; both the
      `esp32-s3-a7670e-4g-httpstest` and `esp32-s3-a7670e-4g` builds →
      **SUCCESS**.
- [ ] **Still incomplete / unproven:** the latest USB-time firmware has **not
      been flashed or tested on hardware**; certificate-verified HTTPS and
      **CA/hostname verification** are **not proven** (SNI being on is **not**
      proof of hostname verification); **sending a position to the map** is not
      done.
- [ ] **Next session:** upload → start the time helper script
      (`scripts/send-utc-time.ps1`) → after the script opens the port, do a
      **physical RESET** → read the HTTPS result.

## First verified GNSS position upload (2026-10-09, COM5)

> **Status: PERFORMED ON HARDWARE (2026-10-09, COM5).** The tracktest firmware
> sent ONE real GNSS fix and the user saw it on the Traccar map. No coordinates
> and no secrets are recorded here.

- [x] **RSA comparison target** (`valid-isrgrootx1.letsencrypt.org`, RSA cert,
      **ISRG Root X1** chain) → **HTTP 200**.
- [x] **Old ECDSA target** (`motosiklet-takip.duckdns.org`, **ISRG Root X2**
      chain) → **710** (SSL session could not be started). Both were tested with
      the SAME rules (TLS1.2, authmode=1, SNI=1, ignorelocaltime=0); certificate
      verification was NEVER disabled.
- [x] **Server (Oracle Caddy):** moved to an **RSA certificate / ISRG Root X1**
      chain.
- [x] **Endpoint:** `/ingest` → local **OsmAnd (Traccar) 5055**; **5055 is NOT
      exposed outward** (reached only through Caddy).
- [x] **Real GNSS fix** for `tuareg660-01` obtained in **~17 seconds**.
- [x] **Upload:** server web root **HTTP 200**, the ONE position upload
      **HTTP 200**; the user **saw the position on the Traccar map**.
- [x] **One upload per boot** (the loop does not send again).
- [ ] **Still required / not done (one-shot tracktest):** the **USB time feed**
      (`TIME:<epoch>`) is the input of the one-shot tracktest; **automatic time**
      and **standalone operation** are not finished; the **negative
      hostname-verification test** (rejecting a wrong hostname/certificate) has
      NOT been run. Continuous tracking WAS verified on 2026-10-09 (next section).

## Continuous tracking verified (2026-10-09, COM5)

> **Status: PERFORMED ON HARDWARE (2026-10-09, COM5).** The continuous tracker
> (`esp32-s3-a7670e-4g-track`) ran and the user confirmed on the Traccar map that
> the data timestamp advances. No coordinates and no secrets are recorded here.

- [x] **Continuous tracking firmware ran on COM5** (`esp32-s3-a7670e-4g-track`).
- [x] **Five position-send cycles** were seen in the log.
- [x] The user **verified the data timestamp advances in Traccar**.
- [x] **UTC came from the GNSS**; no USB `TIME_REQUEST` was needed in this run.
- [x] **TLS context 2 / ISRG Root X1** was used (TLS1.2, authmode=1, SNI=1,
      ignorelocaltime=0; certificate verification was NOT disabled).
- [x] **GNSS readiness recovery fix.** When preparation is `NOT ready` the long
      `AT+CGPSINFO` poll is now SKIPPED, and the FIRST preparation failure applies
      at most **ONE controlled power-cycle per boot** (ON is only sent after a
      verified OFF; no power command on a desynced channel). Safe, raw-free
      diagnostics show the initial power state and each probe's terminal outcome.
- [ ] **Not measured in this log:** the **HTTP status code** of each send and the
      **exact 60-second interval** (only five cycles and the advancing timestamp
      were observed).
- [ ] **Still not done:** the **power-off/restart** test and the **office** test.

## GNSS quality parsing fix + stationary verification (2026-10-10, COM5)

> **Status: PERFORMED ON HARDWARE (2026-10-10, COM5).** No coordinates, KML or
> raw device answer are recorded here.

- [x] **CGNSSINFO parsing:** the Foreign/Galileo layout (mode + four
      constellation counts) with an **empty count field** is recognised (an
      empty count is "not reported" and never breaks the visible total); the
      device reports the CGNSSINFO coordinates as **decimal degrees**, now
      handled by a bounded decimal-degree parser (lat ≤90, lon ≤180, 1..9
      fraction digits, N/S + E/W markers; both coordinates must share ONE form).
- [x] **CGPSINFO parsing is preserved** (`parseDdmm`/CGPSINFO path unchanged);
      the `(0,0)` send guard is preserved; quality thresholds / TLS / movement
      filter unchanged.
- [x] **Checks:** `pio test -e native` → **289/289 PASSED**; the
      `esp32-s3-a7670e-4g-track` build → **SUCCESS**.
- [x] **COM5 upload (once):** esptool reported `Hash of data verified.` for **all
      four** written regions.
- [x] **Device:** the quality fields are now **recognised**; fix mode **3 (3D)**,
      reported satellites **32–35**, PDOP **5.8–6.4**, HDOP **3.5–4.1**; low-DOP
      samples were **rejected** with the real reason (**"HDOP too high"**) and a
      better fix was accepted.
- [x] **A median anchor was built from three quality fixes** and one position
      send was attempted.
- [x] **User confirmed** the Traccar data timestamp **advances**.
- [x] **Inspected KML:** the 10 records share the SAME coordinates; the distance
      between records is **0 m**. This is the **stationary test succeeding**, and
      does NOT mean the absolute position error is zero or that the movement test
      is complete.
- [ ] **Not done:** the **five-sample weighted average** is not implemented; the
      **HTTP status codes** and the **exact send interval** were not measured in
      this observation; the **movement test** and the **hostname negative test**
      have not been run.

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
- [x] `pio test -e native` → 183/183 hardware-free host tests pass — **verified**
      (see [`hardware-verification.md`](hardware-verification.md#82-hardware-free-host-tests))
- [x] `pio run --target upload` — **verified on hardware** (COM5, 2026-10-06;
      esptool reported `Hash of data verified.` for every written region)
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
| 8 | **Packet attach** (`AT+CGATT?`) | `+CGATT: 1` = attached, `+CGATT: 0` = detached. A rejected/unknown answer shows `[UNKNOWN]` (never a false PASS) | | |
| 9 | **PDP contexts** (`AT+CGDCONT?`) | per line: **context id** + **PDP type** + **APN present/absent**. The APN **value** is never shown (masked) | | |
| 10 | **PDP active** (`AT+CGACT?`) | per line: context id + **active/inactive** | | |
| 11 | **Data context** (`AT+CNACT?`) | if supported: id + active/inactive (**assigned IP masked**). An unsupported/`ERROR` command shows `[UNKNOWN]` — not a PASS and not "inactive" | | |
| 12 | **GNSS power** (`AT+CGNSSPWR=1`) | `+CGNSSPWR: READY!`. A rejected/errored command shows `[UNKNOWN]` and must **not** be read as "GNSS unsupported" | | |
| 13 | **GNSS fix** (`AT+CGPSINFO`) | validated coordinates (N/S/E/W + degree/minute ranges), or an explicit "no fix" / "malformed data" reason | | |
| 14 | **Internet transport** (`AT+CGATT?` + `AT+CGACT?` + HTTP) | runs **only** when attached AND a context is active; one `GET http://example.com/`. A valid HTTP status (100–599) shows `[PASS]` with the code and response length (**HTTP response body not read by the ESP32**). Unsupported → `[UNKNOWN]`; timeout / `status 0` → not a PASS | | |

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
Packet attach (CGATT) : ______________________________________________
PDP contexts (CGDCONT): ______________________________________________
PDP active (CGACT)    : ______________________________________________
Data context (CNACT)  : ______________________________________________
HTTP status / length  : ______________________________________________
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
- [ ] The packet-data stage is **read-only**: no APN write/change, no PDP context
      activation/deactivation, and no ping/DNS/HTTP/MQTT/Traccar connection
- [ ] The APN **value** and any assigned **IP address** never appear in the log;
      only context id, PDP type, APN present/absent and attached/active are shown
- [ ] An unsupported command (`AT+CNACT?` → `ERROR`) is reported as `[UNKNOWN]`,
      never as a false PASS
- [ ] The HTTP check runs **only** when `AT+CGATT?` is attached AND a PDP context
      is active; otherwise it is `[SKIP]` and no HTTP command is sent
- [ ] The HTTP check sends no IMEI/coordinates/APN/device data, does not read the
      HTTP response body from the modem or print it, and **always** sends
      `AT+HTTPTERM` on every path
- [ ] A valid HTTP status is `[PASS]`; a timeout or `status 0` is **not** a PASS,
      and a rejected `AT+HTTPINIT` is `[UNKNOWN]`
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
| `AT+CNACT?` returned `ERROR` | Unsupported/absent on this firmware build. Shown as `[UNKNOWN]`, **not** a FAIL and **not** "context inactive". |
| No PDP context shown | `AT+CGDCONT?` was rejected or its answer could not be parsed → `[UNKNOWN]`, never reported as "no contexts defined". |
| HTTP `[SKIP]` | Preconditions not met: `AT+CGATT?` not attached, or no active `AT+CGACT?` context. The stage never activates a context itself. |
| HTTP `status 0` (`[FAIL]`) | The request failed before any HTTP response (likely DNS or connection). `AT+HTTPACTION` does not separate the two. |
| HTTP timeout (`[UNKNOWN]`) | No `+HTTPACTION` within 30 s. The check is bounded and never hangs. |
| `AT+HTTPINIT` returned `ERROR` | HTTP is unsupported/absent on this build → `[UNKNOWN]`, never a PASS. |
| GNSS: no fix | Connect the GNSS antenna; test outdoors or near a window; first fix can take ~1 minute (the whole section is bounded to ≈3 minutes) |
| GNSS: "malformed data" | The `+CGPSINFO` answer failed field/range validation. It is deliberately **not** reported as a fix; re-check the module/firmware build. |
| GNSS: `AT+CGNSSPWR` errored | Reported as `[UNKNOWN]`, **not** "unsupported": either the command is missing from this firmware build, or the module was busy/not ready. |
| `line not quiet` / `BusyLine` | The modem never stopped sending, so the client refused to run a command it could not attribute. Repower and retry. |

---

## 6. Out of scope (by design — do not expect these)

- IMEI writing / cloning (`AT+SIMEI` is never used)
- APN writing/changing (`AT+CGDCONT=...`) and PDP context activation/deactivation
  (`AT+CGACT=...` / `AT+CNACT=...`) — the packet-data stage is **read-only**
- Ping / DNS / MQTT / Traccar connectivity tests
- Reading the HTTP response body from the modem or printing it, or uploading data
  to Traccar/HTTP (the HTTP check reads **only** the status code and response
  length)
- Free-form interactive AT console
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

---

## 8. Packet data + HTTP transport result (2026-10-05, COM3)

Real-hardware run of the **read-only packet-data stage** and the **bounded HTTP
transport check** (firmware flashed over COM3, serial output transcribed below).
The package never wrote/changed the APN and never activated/deactivated a context.

| Check | Observed | Pass? |
|---|---|---|
| Packet attach (`AT+CGATT?`) | **attached** (`+CGATT: 1`) | PASS |
| PDP contexts (`AT+CGDCONT?`) | **cid 1 and cid 8**, PDP type `IP`, APN **present** (value masked) | PASS |
| PDP active (`AT+CGACT?`) | **cid 1 and cid 8 active** | PASS |
| Data context (`AT+CNACT?`) | **unsupported / `[UNKNOWN]`** (returned ERROR; not a false PASS) | UNKNOWN |
| Internet transport (HTTP) | `GET http://example.com/` → **HTTP 200**, response length **577 bytes** (HTTP response body not read from the modem or printed by the ESP32) | PASS |
| HTTP service term (`AT+HTTPTERM`) | **successful** | PASS |

Recorded values:

```
Packet attach (CGATT) : attached
PDP contexts (CGDCONT): cid 1 + cid 8, type IP, APN present (value masked)
PDP active (CGACT)    : cid 1 + cid 8 active
Data context (CNACT)  : unsupported -> UNKNOWN
HTTP GET              : http://example.com/
HTTP status / length  : 200 / 577 bytes
HTTPTERM              : successful
Internet transport    : PASS
APN change            : none (read-only)
Context activation    : none (read-only)
```

Interpretation: the SIM has **real packet-data internet access**. The modem is
attached, two PDP contexts (cid 1 and cid 8) are defined with an APN and are
active, and a plain HTTP `GET` reached a public web server and returned **HTTP
200** with a 577-byte body. The HTTP response body is **not read from the modem
or printed by the ESP32** -- only the status code and response length are shown.
The modem firmware build does not expose `AT+CNACT?`; it returned `ERROR` and was
correctly reported as `[UNKNOWN]`, never as a PASS. The whole stage is fully
read-only: the APN was not changed and no PDP context was activated or
deactivated.

---

## 9. GNSS antenna / signal result (2026-10-05, COM3)

Real-hardware run of the **read-only GNSS antenna/signal stage** (firmware flashed
over COM3; the 30 s NMEA/GSV measurement is transcribed below). **No modem/GNSS
configuration value was written.**

| Check | Observed | Pass? |
|---|---|---|
| Antenna aux supply (`AT+CVAUXS?`) | **ON** | PASS |
| Aux voltage (`AT+CVAUXV?`) | **3000 mV** | PASS |
| GNSS mode (`AT+CGNSSMODE?`) | **3** | PASS |
| NMEA sentence list (`AT+CGNSSNMEA?`) | **1,0,1,1,1,0,0,0** | PASS |
| NMEA rate (`AT+CGPSNMEARATE?`) | **1** | PASS |
| NMEA sentences seen | **GGA=yes, GSV=yes, RMC=yes** | PASS |
| Satellites in view | **8** (GPS=8, GLONASS=0, Galileo=0) | — |
| Unique satellites with signal | **2** (formerly miscounted as `60`) | PASS |
| Satellites used for a fix | **0** | — |
| C/N0 max / avg | **22 / 21 dBHz** (weak) | — |
| NMEA fix | **no** | UNKNOWN (not a FAIL) |
| Bounded 10-min search (earlier run) | **19 rounds / 600 s, no fix** | UNKNOWN (not a FAIL) |

Recorded values:

```
Antenna supply (CVAUXS) : ON
Aux voltage (CVAUXV)    : 3000 mV
GNSS mode (CGNSSMODE)   : 3
NMEA list (CGNSSNMEA)   : 1,0,1,1,1,0,0,0
NMEA rate (CGPSNMEARATE): 1
Sentences seen          : GGA=yes GSV=yes RMC=yes
Satellites in view      : 8 (GPS=8, GLONASS=0, Galileo=0)
Unique sats w/ signal   : 2
Satellites used         : 0
C/N0 max / avg          : 22 / 21 dBHz
NMEA fix                : no
10-min fix search       : 19 rounds / 600 s, no fix
```

Interpretation: the **antenna works and receives a signal**, but in the
office/window setting only **2 unique satellites carried a weak signal** (C/N0
max/avg 22/21 dBHz) and **0 satellites were used**, so no fix is possible -- a
**satellite-signal / visibility** situation, not a query or firmware-support
problem. The bounded 10-minute search also produced **no fix in 19 rounds /
600 s** (reported as UNKNOWN, never a false PASS). The former `with-signal=60`
value was a **repeated-GSV counting error**, now fixed by **unique
(constellation + PRN) counting** and **confirmed on the device as 2**. The
**measured-aware Summary** was also confirmed on the device: results measured
before a later condition kept their real PASS/FAIL/UNKNOWN values.

---

## 10. Near-window GNSS fix result (2026-10-06, COM5)

Real-hardware run of this firmware, flashed over **COM5** (esptool reported
`Hash of data verified.` for every written region). The GNSS engine reached
**READY** after `AT+CGNSSPWR=1`, and a **validated fix** was obtained. The
multi-constellation satellite counting, the 5/6-digit coordinate parser fix and
the GNSS readiness flow were all confirmed on the device. **No coordinate was
printed** (all coordinates are masked).

| Check | Observed | Pass? |
|---|---|---|
| GNSS engine readiness (`AT+CGNSSPWR=1` → `+CGNSSPWR: READY!`) | **READY** | PASS |
| GNSS fix (`AT+CGPSINFO`) | **validated FIX** (coordinates masked; a **5-digit** coordinate was accepted) | PASS |
| NMEA sentences seen | **GGA=yes, GSV=yes, RMC=yes** | PASS |
| Satellites in view | **25** (GPS=15, GLONASS=9, Galileo=1) | PASS |
| Satellites used for fix | **10** | PASS |
| Unique satellites with signal | **16** | PASS |
| C/N0 max / avg | **42 / 33 dBHz** | PASS |
| NMEA fix | **yes** | PASS |
| Antenna aux supply (`AT+CVAUXS?`) / aux voltage (`AT+CVAUXV?`) | **ON / 3000 mV** | PASS |
| Bounded 10-minute fix search | **SKIP** (a fix was already obtained) | — |
| `AT+CGNSSINFO` field layout | non-empty payload, but the current parser found **no valid quartet** → recorded as a **separate parser-compatibility item**; **not** a hardware GNSS fault and does **not** invalidate the validated fix | UNKNOWN (follow-up) |

Recorded values:

```
GNSS engine            : READY
CGPSINFO               : validated FIX (coordinates masked)
NMEA sentences         : GGA=yes GSV=yes RMC=yes
Satellites in view     : 25 (GPS=15, GLONASS=9, Galileo=1)
Satellites used        : 10
Unique sats w/ signal  : 16
C/N0 max / avg         : 42 / 33 dBHz
NMEA fix               : yes
Antenna supply         : ON / 3000 mV
10-min fix search      : SKIP (fix already obtained)
Coordinates printed    : none (masked)
```

Interpretation: with a better sky view the GNSS path produced a **real fix**, so
the earlier "no fix" was a satellite-signal / visibility situation, not a query
or firmware-support problem. The multi-constellation total (15 + 9 + 1 = 25)
confirms the **unique (constellation + PRN)** counting on the device, and the
accepted 5-digit coordinate confirms the **1..6-digit precision** parser fix. The
`AT+CGNSSINFO` answer needs a **separate parser-compatibility review** for its
firmware-specific field layout; it is recorded as a follow-up and does **not**
call the hardware fix into question. Coordinates are never printed (masked).

---

## 11. Continuous tracking + bounded GNSS AT resync (2026-10-09, COM3)

> **Status: PARTIALLY PERFORMED ON HARDWARE.** Only the bounded AT resync was
> observed on the device. A valid GNSS fix and a position upload were **NOT**
> observed, so continuous HTTP upload is **NOT proven**.

Real-hardware run of the opt-in `esp32-s3-a7670e-4g-track` environment
(`DIAG_TRACK_LOOP=1`). No coordinates and no secrets are recorded here.

| Check | Observed | Pass? |
|---|---|---|
| Target port | COM3 `USB VID:PID=1A86:55D3 SER=5B90154829` (CH343) | PASS |
| Old firmware behaviour | permanent `DESYNCED` during GNSS acquisition on two separate boots | FAIL (fixed) |
| Flashed fixed firmware | upload SUCCESS; `Hash of data verified.` on all four regions | PASS |
| Bounded AT resync on device | `[stage] GNSS AT resync (bounded drain + re-handshake)` observed; the run resumed the `acquire GNSS fix + UTC` flow **without** a permanent `DESYNCED` | PASS |
| Valid GNSS fix | **not observed** (office environment) | NOT MEASURED |
| Position upload over `/ingest` | **not observed** — continuous HTTP upload is **NOT proven** | NOT MEASURED |

Recorded values:

```
Target port            : COM3 (1A86:55D3, SER 5B90154829)
Old firmware           : permanent DESYNCED during GNSS acquisition (x2 boots)
Fixed firmware upload  : SUCCESS; Hash of data verified on all 4 regions
Resync stage on device : observed; run resumed without permanent DESYNCED
GNSS fix               : none observed (office)
Position upload        : none observed (NOT proven)
Coordinates/logs       : none (no coordinate, URL, IMEI or secret recorded)
```

Interpretation: the fix removes the **permanent** desync caused by a single
GNSS poll timeout -- a bounded drain + `AT` re-handshake now recovers the link
and the acquisition continues. It does **not** claim that a fix or an upload
happened in the office; those remain unverified and must be re-tested with a
clear sky view. The negative hostname-verification test is also still pending.
