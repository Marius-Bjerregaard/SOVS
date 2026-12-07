# Ændringslog — e-Golf OCU-transport (SOVS-port)
**Dato:** 2026-06-03  
**Session:** Claude Opus 4.8 / Sonnet 4.6  
**Grundlag:** SOVS/CAN-ReverseEngineering/EGOLF-PROTOCOL-SPEC.md (bekræftet på bil 2026-06-02)

---

## Kerneproblem løst

Den eksisterende kode forsøgte at styre klima/lade via VW e-Up'ens `0x69E`-protokol
(+ `0x5A7`/`0x5A9` OCU-heartbeat). Dette virkede aldrig, fordi `0x69E` ikke
eksisterer på e-Golf-bussen (den er MQB, ikke PQ). Reverse-engineering i SOVS
bekræftede den rigtige protokol; denne session erstatter hele det forkerte lag.

---

## Protokol-opsummering (hvad der er implementeret)

### Presence (keeps the profile interface alive)
- 8× AUTOSAR-NM frames (`0x1B0000NN`) ~200 ms cadence, inkl. den kritiske:
  `0x1B000067 = 67 00 44 85 10 00 00 00`  (node 0x67 = OCU, byte3=0x85 = climate PN)
- Sendes KUN mens en kommando kører / fjern-klima/lade er aktiv — slippes derefter.

### Profilkanal (29-bit extended)
- Kommandoer: `0x17332501` | Svar fra klima-ECU: `0x17332510`
- Ingen UDS session/security access.
- Profil-sekvens: READ (6 frames `19 xx`) → WRITE (C0–C3) → ACTIVATE (`29 58 00 01/00`).
- Profil-struktur: samme `0x2959` "Optionen"-layout som e-Up.

### Feltindkodninger i write-frames
| Felt      | Frame | Byte | Indkodning |
|-----------|-------|------|------------|
| MODE      | C0    | b1   | bit0=charge, bit1=climate, bit2=on-battery |
| REAR      | C0    | b2   | 0x03=rudeopvarmning til, 0x00=fra |
| CLIMIT    | C0    | b3   | max ladestrøm, direkte Ampere |
| MINSOC    | C0    | b4   | min SoC %, direkte |
| CC_TEMP   | C1    | b6   | `raw = (°C − 10) × 10` |

### Status-frames (read-only, dekodet)
| CAN ID  | Felt | Afkodning |
|---------|------|-----------|
| `0x3B5` | b0   | `0x86` = klima ON, `0x00` = OFF (primær indikator) |
| `0x569` | b1/b5| `b1=0xC0 & b5=0x09` = AC kørende; `b1=0x00` = OFF |
| `0x594` | b1   | ladestrøm i 0.2 A-steps (`0x50` = 16 A); `0x00` = ikke ladet |
| `0x3D0/0x3D1` | b0 | `0x02` = LÅST, `0x00` = ULÅST (read-only; ingen aktuering mulig) |
| `0x17332510` | C0-frame | profil climit/minSoC; TEMP-frame: klima-temp |

---

## Ændrede filer

### `vehicle_vwegolf.h` — **Komplet omskrivning**

**Fjernet (det hele er e-Up arv der aldrig virkede):**
- `VWG_P0_*` konstanter (Profile0 state machine)
- `m_p0_*` medlemsvariabler
- `m_cc_on`, `m_fas_counter_on/off` (heartbeat-ramp)
- `m_charge_sem`, `m_current_sem`, `m_p0_mutex`, `m_p0_timer`
- `m_is_control_active`, `m_lock_requested`, `m_unlock_requested`
- `m_horn_requested`, `m_indicators_requested`, `m_panic_mode_requested`
- `m_mirror_fold_in_requested`, `m_climate_control_temp/on_battery`
- `P0*` metoderne (P0StartOp, P0Request, P0ReadFrame, P0Write, P0Activate, P0TimerCallback)
- `SendOcuHeartbeat`, `CommandMirrorFoldIn`, `CommandHorn`, `CommandIndicators`, `CommandPanic`

**Tilføjet:**
- `VWEG_OCU_*` konstanter (session state machine, profil-kanal IDs, MODE-bits, limits)
- `m_ocu_*` medlemsvariabler (state, tick, mode, rear, climit, minsoc, temp, activate, etc.)
- `m_profile_climit`, `m_profile_minsoc`, `m_profile_temp` (sidst læste profil)
- `m_ocu_timer` (100 ms auto-reload), `m_ocu_mutex` (recursive)
- `OcuStartSession`, `OcuStopSession`, `OcuTick`, `OcuTimerCb`, `OcuSendPresence`, `OcuTxCmd`

**Ændret:**
- `Ticker10` fjernet fra `protected:` (funktionen er slettet)

---

### `vehicle_vwegolf_charge.cpp` — **Komplet omskrivning**

**Fjernet:**
- Hele den gamle P0-state-machine (P0TimerCb, P0StartOp, P0Request, P0IncomingFrame,
  P0ReadFrame, P0Write, P0Activate, P0TimerCallback, StartStopCharge, SetChargeCurrentAmps, CCTempSet)
- `CommandStartCharge`, `CommandStopCharge`, `CommandSetChargeCurrent`, `CommandClimateControl`
  (gammel implementering der sendte på `0x69E`)

**Tilføjet:**
- `OcuLock` RAII-klasse (recursive mutex)
- `OcuSendPresence()` — sender de 8 NM-frames én gang
- `OcuTxCmd()` — sender én frame på `0x17332501`
- `OcuStartSession()` — starter 100 ms timeren og sætter alle session-parametre
- `OcuStopSession()` — stopper timer + frigiver NM-presence
- `OcuTick()` — 100 ms handler: holder presence, driver READ→WRITE→ACTIVATE-sekvensen,
  bekræfter via status-metrics, skifter til HOLD, holder til klimaen stopper
- `CommandClimateControl(bool on)` — bruger `xvg.cc_temp`, `cc_onbat`, `cc_rearheat`
- `CommandStartCharge()` — tjekker chargeport, starter charge-session
- `CommandStopCharge()` — starter OFF-session
- `CommandSetChargeCurrent(milliamps)` — gemmer i config, re-writer profil hvis lader nu
- `CommandWakeup()` — read-only session (presence + profil-read, ingen write/activate)

**Config-parametre (nye/ændrede):**

| Param (`xvg.*`) | Default | Betydning |
|-----------------|---------|-----------|
| `cc_temp`       | 21      | Klima-mål °C (16–30) |
| `cc_onbat`      | **true** (var false) | Tillad klima/lade på batteri |
| `cc_defrost`    | false   | Forrude-opvarmning med klima (ny) |
| `chg_climit`    | 16      | Max ladestrøm A (5–16) |
| `chg_minsoc`    | 0       | Min SoC % i profil (ny) |

> **Omdøbt config-parameter:**
> `cc_rearheat` (brugt i kodeudkast) → `cc_defrost` (forrude-opvarmning, matcher eksisterende app)

**Fjernede config-parametre** (virker ikke mere):
> `ocu_passive`, `ocu_legacy`, `send_5a9`, `ring_enable`

---

### `vehicle_vwegolf.cpp` — Delvis omskrivning

**Fjernet:**
- `SendOcuHeartbeat()` (hele funktionen — 0x5A7/0x5A9 virker ikke på e-Golf)
- `CommandWakeup()` gammel version (sendte `0x17330301` + `0x1B000067` med forkert data)
- `CommandMirrorFoldIn()`, `CommandHorn()`, `CommandIndicators()`, `CommandPanic()`
- `Ticker10()` (hentede cc_temp/cc_onbat config; ikke nødvendig)
- Ring-protokol: case `0x400`/`0x40C`/`0x436`/`0x439` (e-Up NM-ring — ingen effekt på e-Golf)
- case `0x69C`/`0x69E` `P0IncomingFrame()` (kommandokanal eksisterer ikke på e-Golf)
- HVAC-sætning fra `0x5EA` (nu ejet af `0x3B5`/`0x569`)
- Lås-afkodning fra `0x583` d[2] (erstattet af `0x3D0`/`0x3D1`)

**Tilføjet på can1:**
- `0x3D0` / `0x3D1`: lås-status (b0=`0x02`=låst) — bekræftet fra fob-captures
- `0x569`: AC-kørende status (b1=`0xC0` & b5=`0x09`) — bekræftet fra SOVS
- `0x3B5` på can1: klima-status (b0=`0x86`=ON) — bekræftet fra SOVS
- `0x3DC` på can1: Gateway_73 EPB + gear — bekræftet bridget af J533 (fra AENDRINGER.md Runde 4)
- `0x17332510`: profil-svar (opdaterer `ms_v_charge_climit`, `m_profile_*`)
- Ticker1: safety-cap (stopper NM-presence efter `VWEG_OCU_HOLD_MAX_S` = 3600 s)

**Ændret:**
- `0x594` b1: ladestrøm i 0.2 A-steps (var d[3] bit5 — ikke bekræftet; nu SOVS-korrekt)
- `CommandLock`/`CommandUnlock`: `NotImplemented` (der er ingen kommandokanal på e-Golf)
- `CommandWakeup`: read-only OCU-session (via charge.cpp OcuStartSession)

**Uændret på can1** (virker allerede):
- `0x187` (gear/RPM/regen), `0x3B1` (12V), `0x3C0` (KL15), `0x6B4` (VIN),
  `0x131` (SoC), `0x191` (BMS I/V), `0x594` resten, `0x59E` (bat-temp),
  `0x5CA` (kapacitet), `0x5EA` (kabintemp), `0x5F5` (range), `0x65A` (motorhjelm),
  `0x66E` (kabintemp sensor), `0x486` (GPS), `0x6B5`/`0x6B7` (udetemperatur/odo)

---

### `docs/index.rst` — Opdateret

- Support-tabel: "Cabin Pre-heat/cool Control" og "Charge Control" sat til **Yes**
- "Lock/Unlock Vehicle": No (lock state er read-only)
- Tilføjet: config-parameter-tabel, "Remote climate / charge control"-sektion med
  protokolbeskrivelse

---

### `tests/` — Opdateret

**mock_ovms.hpp:**
- Tilføjet: FreeRTOS timer/semaphore stubs (xTimerCreate/Start/Stop/Delete,
  xSemaphoreCreateRecursiveMutex, xSemaphoreTakeRecursive, vSemaphoreDelete, etc.)
- Tilføjet: `ESP_FAIL = -1`, `pdTRUE/pdFALSE/pdPASS`, `SM_STALE_MIN`
- Tilføjet: `MyMetrics` struct med `InitInt()`, `MyNotify` struct med `NotifyString(f)()`
- Tilføjet: manglende metrics (`ms_v_charge_climit`, `ms_v_bat_12v_*`, `ms_v_mot_rpm`,
  `ms_v_env_handbrake`, `ms_v_env_regenbrake`, `ms_v_env_awake`)
- Tilføjet: `CommandStartCharge`, `CommandStopCharge`, `CommandSetChargeCurrent` i base-klassen
- Tilføjet: `SetParamValueInt`, `SetParamValueBool` i OvmsConfig

**mock/freertos/**: Nye stub-headers (FreeRTOS.h, semphr.h, timers.h)  
**mock/ovms_notify.h**: Ny stub-header  
**mock_ovms.cpp**: Tilføjet `MyMetrics` og `MyNotify` globals

**Makefile**: Tilføjet `../src/vehicle_vwegolf_charge.cpp` til `SRC`

**test_can_decode.cpp**:
- Alle `IncomingFrameCan3` → `IncomingFrameCan1` (KCAN er can1)
- `test_vin_0x6B4`: `Can2` → `Can1`
- Tilføjet 5 nye test-funktioner (11 assertions):
  - `test_climate_0x3B5`, `test_climate_0x569`
  - `test_charge_current_0x594`, `test_lock_0x3D0`
  - `test_profile_0x17332510`

**test_crtd_replay.cpp**: dispatch-routing opdateret (bus 1 + legacy bus 3 → Can1)  
**candumps/kcan-synthetic.crtd**: Bus-label ændret fra `3R11` til `1R11`

**Resultat: 39/39 tests passed (native WSL, g++ 11.4)**

---

## Can2 (FCAN/Powertrain) — status

### Din opsætning: single-bus (KCAN kun)
`IncomingFrameCan2` modtager aldrig frames. Det er korrekt. J533-gatewayen bridge'r
de relevante FCAN-frames over på KCAN (can1).

### FCAN-frames bekræftet bridget til can1 (fra brugerens log, AENDRINGER.md Runde 4)
| Frame   | Indhold | Status på can1 |
|---------|---------|----------------|
| `0x187` | Gear, RPM, regen | ✅ allerede |
| `0x3B1` | 12V batteri | ✅ allerede |
| `0x3B5` | Klima ON/OFF | ✅ tilføjet denne session |
| `0x3BE` | KL15 | ikke tilføjet (redundant med 0x3C0) |
| `0x3DC` | EPB/håndbremse + gear | ✅ tilføjet denne session |
| `0x3C0` | KL15 | ✅ allerede |

### FCAN-frames **ikke** bekræftet bridget til can1
| Frame   | Indhold | Handling |
|---------|---------|----------|
| `0xAD`  | Getriebe_11 gear | Kun i can2 — afventer bekræftelse |
| `0x65C` | BMS bat-temp/spænding | Kun i can2 — afventer bekræftelse |

Begge disse håndteres stadig korrekt i `IncomingFrameCan2` til dual-bus-opsætninger.

---

## Metrics ændringer (til app/backend-agent)

### Ny adfærd (ændret semantik)
| Metric | Før | Nu |
|--------|-----|----|
| `ms_v_env_locked` | fra `0x583` d[2] b1 (uverificeret) | fra `0x3D0`/`0x3D1` b0==`0x02` (bekræftet) |
| `ms_v_env_hvac` | fra `0x5EA` remote_mode | fra `0x3B5` b0==`0x86` + `0x569` b1/b5 (bekræftet) |
| `ms_v_charge_inprogress` | fra `0x594` d[3] bit5 (uverificeret) | fra `0x594` b1 > 0 (bekræftet) |
| `ms_v_charge_current` | ikke sat fra CAN | fra `0x594` b1 × 0.2 A (bekræftet) |
| `ms_v_charge_climit` | sat fra P0-profil-svar (0x69E) | sat fra `0x17332510` profil-svar (bekræftet) |
| `ms_v_env_handbrake` | kun fra can2 `0x3DC` | nu også fra can1 `0x3DC` (bridget) |

### Nye config-parametre
- `xvg.cc_rearheat` (bool, default false): rudeopvarmning med klima
- `xvg.chg_minsoc` (int, default 0): min SoC % i ladeprofillen

### Fjernede config-parametre (virker ikke mere)
`xvg.ocu_passive`, `xvg.ocu_legacy`, `xvg.send_5a9`, `xvg.ring_enable`

### Fjernede kommandoer (via 0x5A7)
`xvg offline`, `xvg fold_mirrors` — fjernet (de sendte på 0x5A7 der nu ikke bruges)

### Async-kommandoer (ingen blocking wait mere)
`CommandClimateControl`, `CommandStartCharge`, `CommandStopCharge`, `CommandSetChargeCurrent`
returnerer nu alle `Success` øjeblikkeligt. Resultatet ses via `ms_v_env_hvac` /
`ms_v_charge_inprogress` + en OVMS notifikation ("info"/"alert") når ECU bekræfter.

---

## Rollback

Alle tre ændrede firmware-filer er i git-tracking:
```bash
git checkout -- vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.cpp
git checkout -- vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.h
# OBS: vehicle_vwegolf_charge.cpp er IKKE i git — hentes fra backup:
cp vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf_charge.cpp.opus47-fixes \
   vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf_charge.cpp
```
