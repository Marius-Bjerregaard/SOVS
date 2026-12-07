# Ændringslog — rollback dokumentation
**Dato:** 2026-05-28
**Reviewer:** Claude Opus 4.7
**Status:** Alle ændringer er gennemført. Brug `git diff` for at se præcis hvad der er ændret.

> **Runde 2 (klimakontrol):** Nederst i denne fil under "RUNDE 2 — KLIMAKONTROL"
> er der tilføjet 6 ændringer (#13-#18) der forsøger at få fjern-klimakontrol til
> at virke, plus en hardware-vejledning. Se KLIMA_HARDWARE.md for det fulde billede.

---

## ROLLBACK

⚠️ **VIGTIGT:** `vehicle_vwegolf_charge.cpp` er IKKE i git-tracking (det er en untracked fil).
Det betyder, at `git checkout` IKKE kan gendanne den. Du skal rette ændringerne manuelt
ud fra ÆNDRING-listen nedenfor.

📌 Den nuværende state (efter alle Opus 4.7 fixes) er sikkerhedskopieret til:
`vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf_charge.cpp.opus47-fixes`

Hvis NOGEN kompilerings-fejl opstår fra mine fixes, kan du sammenligne mod det.

For de tre andre filer der ER i git-tracking:

**Rul tracked ændringer tilbage:**
```bash
cd /home/marius/OVMS3
git checkout -- vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.cpp
git checkout -- vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.h
git checkout -- vehicle/OVMS.V3/components/can/src/canlog_vfs.cpp
```

**For `vehicle_vwegolf_charge.cpp` — manuel rollback:**

Hvis du har behov for at rulle den specifikke fil tilbage, så:

1. Åbn `vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf_charge.cpp`
2. Find og fjern hver af mine ændringer baseret på "ÆFTER" → "FØR" i listen nedenfor.

Specifikt for charge.cpp har jeg ændret:
- Lines 33-50: Tilføjet anonym namespace med P0Lock-klassen — fjern den
- Linie ~64-65: `P0Lock lock(m_p0_mutex); if (!lock.ok()) {...}` — fjern de 2 linjer
- Linie ~103-106: WriteStandard retur-tjek i P0Request — fjern if-blok og returner til simpelt kald
- Linie ~115-116: `P0Lock lock(m_p0_mutex); if (!lock.ok()) {...}` i P0IncomingFrame
- Linie ~310-353: 5x WriteStandard retur-tjek i P0Write (fjern if-blokke)
- Linie ~385-388: WriteStandard retur-tjek i P0Activate
- Linie ~398-399: `P0Lock lock(m_p0_mutex); if (!lock.ok()) {...}` i P0TimerCallback
- Linie ~583: `if (on && ...)` → `if (...)` (revertér til ON-only check)

**Se hvad der er ændret (kun for tracked filer):**
```bash
git diff vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.cpp
git diff vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.h
git diff vehicle/OVMS.V3/components/can/src/canlog_vfs.cpp
```

---

## ÆNDREDE FILER

1. `vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.cpp`
2. `vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.h`
3. `vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf_charge.cpp`
4. `vehicle/OVMS.V3/components/can/src/canlog_vfs.cpp`

INGEN ændringer i sdkconfig (kræver rebuild — brugeren bør gøre dette manuelt om ønsket).

---

## ÆNDRING 1: KRITISK — Locked-bit regression rettet

**Fil:** `vehicle_vwegolf.cpp:284`
**Type:** Bug-fix

**FØR:**
```cpp
StandardMetrics.ms_v_env_locked->SetValue(d[2] & 0x1);
```

**EFTER:**
```cpp
StandardMetrics.ms_v_env_locked->SetValue((d[2] & 0x2) >> 1);
```

**Begrundelse:** Kommentaren siger "d[2] bit 1: locked externally". Bit 1 = mask 0x2, ikke 0x1. Logsætningen lige under brugte allerede den rette bit. Bug er gendannet fra .bu backup.

**Hvis fejl:** Rul vehicle_vwegolf.cpp tilbage. Den oprindelige (buggy) opførsel vil rapportere låst/ulåst forkert.

---

## ÆNDRING 2: CAN VFS LOGGING — Mutex + fflush

**Fil:** `canlog_vfs.cpp:107-128`
**Type:** Stabilitet — fix race + datasikkerhed

**FØR:**
```cpp
void canlog_vfs_conn::OutputMsg(CAN_log_message_t& msg, std::string &result)
  {
  m_msgcount++;

  if ((m_filters != NULL) && (! m_filters->IsFiltered(&msg.frame)))
    {
    m_filtercount++;
    return;
    }

  if (result.length()>0)
    {
    fwrite(result.c_str(),result.length(),1,m_file);
    m_file_size += result.length();
    }
  }
```

**EFTER:**
```cpp
void canlog_vfs_conn::OutputMsg(CAN_log_message_t& msg, std::string &result)
  {
  m_msgcount++;

  if ((m_filters != NULL) && (! m_filters->IsFiltered(&msg.frame)))
    {
    m_filtercount++;
    return;
    }

  if (result.length()>0)
    {
    // Lock against concurrent Close() which closes m_file:
    OvmsRecMutexLock lock(&m_logger->m_cmmutex);
    if (m_file == NULL) return;
    fwrite(result.c_str(),result.length(),1,m_file);
    m_file_size += result.length();
    // Periodic flush so log survives a crash / power loss:
    if ((m_msgcount % 100) == 0)
      fflush(m_file);
    }
  }
```

**Begrundelse:** 
1. Mutex beskytter mod race med `Close()` der nuller `m_file`. Recursive mutex (allerede taget af canlog::OutputMsg) er sikker.
2. `fflush(m_file)` hver 100 beskeder sikrer at log ikke mistes ved crash. Tradeoff: SD-write hver ~33ms ved fuld traffic = bedre datasikkerhed, lidt mere SD-slid.

**Hvis fejl:** Rul tilbage. CAN-logging vil fortsætte uden flush (data tabes ved crash), og race-condition mellem log og close kan crashe firmwaren.

---

## ÆNDRING 3: e-Golf ClimateControl — Bevarer charge-bit

**Fil:** `vehicle_vwegolf_charge.cpp:581-586`
**Type:** Bug-fix

**FØR:**
```cpp
bool cc_onbat = MyConfig.GetParamValueBool("xvg", "cc_onbat", false);
int  mode = cc_onbat ? 6 : 2;   // climate-only modes
if (on && StandardMetrics.ms_v_charge_inprogress->AsBool()) mode += 1;  // add charge bit
```

**EFTER:**
```cpp
bool cc_onbat = MyConfig.GetParamValueBool("xvg", "cc_onbat", false);
int  mode = cc_onbat ? 6 : 2;   // climate-only modes
// Preserve charging bit regardless of whether we're turning climate on/off,
// so that disabling climate while charging does not also stop the charge.
if (StandardMetrics.ms_v_charge_inprogress->AsBool()) mode += 1;
```

**Begrundelse:** Da `on=false`, blev charge-bit ikke sat — det stoppede ladningen utilsigtet når brugeren slukkede for klima.

**Hvis fejl:** Det er muligt at OCU faktisk forventer at klimakontrol kommer uden charge-bit i en specifik scenario. Hvis problemer, rul tilbage.

---

## ÆNDRING 4: P0Write — Tjek retur-værdi

**Fil:** `vehicle_vwegolf_charge.cpp:288-354`
**Type:** Robusthed

**FØR:** Hvert af 5 `m_can1->WriteStandard(...)` opkald uden returtjek.

**EFTER:** Hver writes med `pdMS_TO_TICKS(20)` queue-wait og log-warning på ESP_FAIL:
```cpp
const TickType_t wait = pdMS_TO_TICKS(20);
...
if (m_can1->WriteStandard(0x69E, 8, d, wait) == ESP_FAIL) {
    ESP_LOGW(TAG, "P0Write: header WriteStandard failed");
}
```

**Begrundelse:** Hvis TX-kø er fuld, droppes frames silently → ufuldstændig Profile0 skrivning. Nu venter vi 20ms per frame for at give plads, og logger fejl.

**Hvis fejl:** P0Write kan blive lidt langsommere. Rul tilbage hvis charge/climate kontrol nu fejler.

---

## ÆNDRING 5: P0Request og P0Activate — Tjek retur-værdi

**Fil:** `vehicle_vwegolf_charge.cpp:103-104` og `385`
**Type:** Robusthed

**FØR:**
```cpp
m_can1->WriteStandard(0x69E, 8, data);  // P0Request
...
m_can1->WriteStandard(0x69E, 4, d);  // P0Activate
```

**EFTER:**
```cpp
if (m_can1->WriteStandard(0x69E, 8, data, pdMS_TO_TICKS(20)) == ESP_FAIL) {
    ESP_LOGW(TAG, "P0Request: WriteStandard failed (TX queue full?)");
    // fall through — timer will retry
}
...
if (m_can1->WriteStandard(0x69E, 4, d, pdMS_TO_TICKS(20)) == ESP_FAIL) {
    ESP_LOGW(TAG, "P0Activate: WriteStandard failed (TX queue full?)");
    // fall through — timer will retry the activate
}
```

**Begrundelse:** Samme som ÆNDRING 4.

---

## ÆNDRING 6: SendOcuHeartbeat — Fjernet vTaskDelay(50)

**Fil:** `vehicle_vwegolf.cpp:880-886`
**Type:** Performance

**FØR:**
```cpp
comfBus->WriteStandard(0x5A7, length, data);

if (MyConfig.GetParamValueBool("xvg", "send_5a9", false)) {
    uint8_t data_5a9[8] = {};
    comfBus->WriteStandard(0x5A9, 8, data_5a9);
}

vTaskDelay(pdMS_TO_TICKS(50));
ESP_LOGV(TAG, "Heartbeat send ID: data 0->7");
ESP_LOGI(TAG, ...);
```

**EFTER:**
```cpp
comfBus->WriteStandard(0x5A7, length, data);

if (MyConfig.GetParamValueBool("xvg", "send_5a9", false)) {
    uint8_t data_5a9[8] = {};
    comfBus->WriteStandard(0x5A9, 8, data_5a9);
}

// Removed vTaskDelay(50) here: this function runs on the events task via
// Ticker1, and a 50 ms sleep every second blocks the events task for 5%
// of its runtime, delaying other tickers. WriteStandard() returns as soon
// as the frame is queued; no delay is required.
ESP_LOGV(TAG, "Heartbeat send ID: data 0->7");
ESP_LOGI(TAG, ...);
```

**Begrundelse:** `SendOcuHeartbeat()` kaldes fra `Ticker1()` på events-task hvert sekund. 50ms ventetid lagde 5% load på events-task og forsinkede andre tickers og hændelser. `WriteStandard` returnerer straks (efter at frame er i køen) — ingen ventetid nødvendig.

**Hvis fejl:** Det er muligt at OCU forventer 50ms mellem heartbeats. Hvis du oplever charge/climate-control fejl efter denne ændring, prøv at sætte det tilbage.

---

## ÆNDRING 7: data[6] OR'ing — Multi-action support

**Fil:** `vehicle_vwegolf.cpp:822-860`
**Type:** Bug-fix

**FØR:** Brugte `=` for at sætte data[6] bits — kun den sidste handling overlevede frame.
```cpp
if (m_horn_requested) {
    tmp_u8 = 1;
    data[6] = (((uint8_t)tmp_u8) >> 0) & 0x1;
    m_horn_requested = false;
}
if (m_lock_requested >= 1) {
    tmp_u8 = 1;
    data[6] = (((uint8_t)tmp_u8) << 1) & 0x2;
    m_lock_requested = false;
}
... (osv for unlock, indicators, panic)
```

**EFTER:** Bruger `|=` (OR-assignment) for at kombinere bits:
```cpp
if (m_horn_requested) {
    data[6] |= 0x1;
    m_horn_requested = false;
}
if (m_lock_requested) {
    data[6] |= 0x2;
    m_lock_requested = false;
}
... (osv)
```

**Begrundelse:** Hvis horn + lock + indicators alle anmodes samtidigt, sendtes kun den sidste handling. Nu kombineres alle.

**Hvis fejl:** Rul tilbage hvis OCU ikke accepterer kombinerede signaler.

---

## ÆNDRING 8: SoC sentinel — accept 0xFF også

**Fil:** `vehicle_vwegolf.cpp:185-194`
**Type:** Bug-fix

**FØR:**
```cpp
case 0x131:  // State of charge. d[3] * 0.5%. 0xFE = "not ready" sentinel (127%).
{
    if (d[3] == 0xFE) break;
    ...
}
```

**EFTER:**
```cpp
case 0x131:  // State of charge. d[3] * 0.5%. 0xFE/0xFF = "not ready" sentinel.
{
    // Both 0xFE (127%) and 0xFF (127.5%) are impossible SoC values used
    // as startup sentinels — discard them.
    if (d[3] >= 0xFE) break;
    ...
}
```

**Begrundelse:** 0xFF = 127.5% SoC er klart ulogisk. Konsistens med 0x59E (BMS temp) som bruger `>= 0xFE`.

---

## ÆNDRING 9: 0x66E cabin temp sentinel — accept 0xFF også

**Fil:** `vehicle_vwegolf.cpp:594-602`
**Type:** Bug-fix

**FØR:**
```cpp
case 0x66E:  // InnenTemp: cabin interior temperature sensor.
{
    if (d[4] == 0xFE) break;
    ...
}
```

**EFTER:**
```cpp
case 0x66E:  // InnenTemp: cabin interior temperature sensor.
{
    // 0xFE/0xFF are the ECU's "not ready" sentinels (decode to 77/77.5°C).
    if (d[4] >= 0xFE) break;
    ...
}
```

---

## ÆNDRING 10: 0x6B7 outside temp — Tilføj sentinel-tjek

**Fil:** `vehicle_vwegolf.cpp:636-645`
**Type:** Bug-fix

**FØR:**
```cpp
tmp_u8 = ((uint8_t)(d[7] & 0xff) << 0) |
         0;  // outerTemp Faktor 0.5 Offset -50, Minimum -50, Maximum 75 [°C] Initial 77
tmp_u8 = (uint8_t)tmp_u8;
tmp_f32 = ((float)tmp_u8) * 0.5F - 50.0F;
StandardMetrics.ms_v_env_temp->SetValue(tmp_f32);  // working
ESP_LOGV(TAG, "0x06B7 outside=%.1f°C", tmp_f32);
```

**EFTER:**
```cpp
tmp_u8 = d[7];
// outerTemp Faktor 0.5 Offset -50, Minimum -50, Maximum 75 [°C] Initial 77.
// 0xFE (77°C) and 0xFF (77.5°C) are above the documented maximum of 75°C,
// and "Initial 77" indicates these are startup sentinels — discard them.
if (tmp_u8 < 0xFE) {
    tmp_f32 = ((float)tmp_u8) * 0.5F - 50.0F;
    StandardMetrics.ms_v_env_temp->SetValue(tmp_f32);
    ESP_LOGV(TAG, "0x06B7 outside=%.1f°C", tmp_f32);
}
```

**Begrundelse:** Ved boot kan udvendig temp vises som 77°C indtil rigtige værdier kommer ind. Sentinel tilføjet.

---

## ÆNDRING 11: SendOcuHeartbeat + CommandWakeup — VLA fjernet

**Fil:** `vehicle_vwegolf.cpp:769-770, 810-813`
**Type:** Kvalitetsforbedring (ikke standard C++)

**FØR:**
```cpp
uint8_t length = 8;
uint8_t data[length];  // VLA — non-standard C++
```

**EFTER:**
```cpp
const uint8_t length = 8;
uint8_t data[8];  // fast størrelse
```

**Begrundelse:** Variable-length arrays er ikke standard C++. GCC tolererer dem, men det er bedre praksis at bruge konstanter.

---

## ÆNDRING 12: P0 State Machine — Recursive Mutex tilføjet

**Fil:** `vehicle_vwegolf.h:153-161`, `vehicle_vwegolf.cpp:64-68, 79-89`, `vehicle_vwegolf_charge.cpp:33-50, 63, 114, 397`
**Type:** Concurrency-fix

**FØR:** P0-state machine modificeret fra events-task, vehicle-task, og timer-task uden synkronisering — race conditions mulige.

**EFTER:**
1. Tilføjet `SemaphoreHandle_t m_p0_mutex` i header
2. Initialiseret med `xSemaphoreCreateRecursiveMutex()` i constructor
3. Slettet i destructor
4. Tilføjet `P0Lock` RAII-klasse i charge.cpp (i anonymt namespace)
5. P0StartOp, P0IncomingFrame, og P0TimerCallback tager nu låsen ved entry

**Vigtig detalje:** Mutex er **recursive** så indre kald (P0StartOp → P0Request → P0Write → P0Activate) som tager låsen igen i samme task, ikke deadlocker.

**Hvis fejl:** Hvis du oplever lockup-problemer, rul tilbage. Den oprindelige kode havde race conditions men virkede sjældent.

---

## SUPPLERENDE ANBEFALINGER (IKKE LAVET)

Disse kræver brugerintervention:

### A. CAN logging queue forøgelse
```
config set can log.queuesize 500
```
Kan gøres uden rebuild.

### B. CAN RX queue forøgelse (kræver rebuild)
Rediger `vehicle/OVMS.V3/sdkconfig`:
```
CONFIG_OVMS_HW_CAN_RX_QUEUE_SIZE=200
```
(Fra 60). Kræver `idf.py reconfigure` og rebuild.

---

## TESTING CHECKLIST

Efter at have flashet de nye firmware:

1. [ ] Tjek at modulet booter normalt (`info` kommando)
2. [ ] Verificer at lås-status nu er korrekt (lås bil, tjek `m v.e.locked`)
3. [ ] Start CAN logging og log i fx 5 minutter, tjek at log-filen er ikke-tom
4. [ ] Test charge-on (`charge start`), charge-off (`charge stop`)
5. [ ] Test climate-on while charging — verificer at charging fortsætter
6. [ ] Test horn + hazard samtidigt (hvis muligt)
7. [ ] Tjek `can can1 status` for `rxbuf_overflow` og `ecc` fejl
8. [ ] Tjek log-fil for `P0Write: ... failed` advarsler

Hvis NOGET er forkert, brug rollback-instruktioner øverst.

---

# RUNDE 2 — KLIMAKONTROL (2026-05-28)

Formål: få fjern-klimakontrol til at virke. Se KLIMA_HARDWARE.md for fuld forklaring.
Sammenlignede med original e-Up-kode (vehicle_vweup/src/vweup_t26.cpp).

## ÆNDRING 13: Lyt efter Profile0-svar på 0x69C (vehicle_vwegolf.cpp ~664)
e-Up modtager P0-svar på 0x69C, ikke 0x69E. Tilføjede 0x69C som case sammen med 0x69E.
ROLLBACK: fjern 'case 0x69C:' linjen, behold kun 'case 0x69E:'.

## ÆNDRING 14: OCU heartbeat working-handshake (vehicle_vwegolf.cpp SendOcuHeartbeat)
Tilføjede data[1]=0x16 + fas_counter 0x60-puls (matcher e-Up). Erstatter gammel p0_hint.
Config-escape: 'config set xvg ocu_legacy yes' giver gammel opførsel.
ROLLBACK: sæt ocu_legacy=yes, eller gendan fra git (filen er tracked).

## ÆNDRING 15: 0x5A9 sendes nu som standard (vehicle_vwegolf.cpp)
send_5a9 default ændret fra false til true (e-Up sender altid 0x5A9).
ROLLBACK: 'config set xvg send_5a9 no'.

## ÆNDRING 16: Ring-protokol (vehicle_vwegolf.cpp ~664 + CommandWakeup)
Porterede 0x400/0x40C/0x436/0x439 -> 0x43D ring-svar + ring-registrering i wakeup.
OPT-IN: kun aktiv med 'config set xvg ring_enable yes' (default OFF).
ROLLBACK: lad ring_enable=no (default), eller gendan fra git.

## ÆNDRING 17: m_cc_on sættes ved klima-succes (vehicle_vwegolf_charge.cpp ~480)
Husker klima-tilstand så heartbeat fortsætter med working-signal.
ROLLBACK: fjern 'm_cc_on = m_p0_activate;' linjen.

## ÆNDRING 18: CommandClimateControl vækker bilen først (vehicle_vwegolf_charge.cpp ~627)
Kalder CommandWakeup() + venter op til 6 sek på at bilen kommer online før P0-operation.
ROLLBACK: gendan til 'if (!m_is_car_online) return Fail;' i starten af funktionen.

## NYE FELTER i vehicle_vwegolf.h
m_cc_on, m_fas_counter_on, m_fas_counter_off (linje 155-157).
ROLLBACK: fjern de 3 linjer (kun nødvendigt hvis du ruller .cpp tilbage).

## VERIFIKATION
- Alle 4 filer: balancerede tuborgklammer og parenteser ✓
- Alle nye medlemsvariabler deklareret i header ✓
- WriteStandard 4-arg + recursive mutex API-signaturer korrekte ✓
- Fuld kompilering IKKE udført her: lokal esp-idf er v3.3.4, projektet kræver v5.0.0.
  Byg med dit normale IDF 5.0-miljø.

---

# RUNDE 3 — PASSIV OCU-TILSTAND (2026-05-28)

Baggrund: CAN-log med OVMS-modulet FJERNET viste stadig 0x5A7 hvert sekund =
der sidder en FABRIKS-OCU i bilen. OVMS kan ikke dele OCU-rollen (to sendere af
samme ID = kollision). Tilføjet en tilstand hvor OVMS ikke udgiver sig for OCU'en.

## ÆNDRING 19: xvg.ocu_passive config (vehicle_vwegolf.cpp)
To steder, begge gated bag 'config set xvg ocu_passive yes' (default no):

1. SendOcuHeartbeat(): returnerer straks (sender INTET 0x5A7/0x5A9) i passiv mode.
2. CommandWakeup(): sender INGEN wakeup-frames (undgår 0x1B000067-kollision),
   sætter blot m_is_control_active=true og returnerer Success.

Resultat: OVMS sender kun Profile0-kommandoer på 0x69E, ikke OCU-presence-frames.

ROLLBACK: sæt 'config set xvg ocu_passive no' (default), eller fjern de to
if-blokke. Filen er git-tracked, så 'git checkout' virker også.

## VIGTIG NOTE om data[1]=0x16 (fra Runde 2)
Den ægte e-Golf-OCU sender 0x5A7 = bare nuller (ikke 0x16 som e-Up). Mit 0x16 var
derfor forkert for e-Golf. Men i ocu_passive sendes 0x5A7 slet ikke, så det er
irrelevant der. Hvis du IKKE bruger passiv mode: sæt 'config set xvg ocu_legacy yes'.

---

# RUNDE 4 — POWERTRAIN/12V PÅ SINGLE-BUS (2026-05-28)

Diagnose: FCAN er ikke separat tilkoblet (single-bus). Powertrain-frames bygges
af J533 over paa komfort-CAN (can1). IncomingFrameCan2 (FCAN-handleren) faar
derfor ingen trafik = doed kode. Bekraeftet i brugerens log at 0x187/0x3B1/0x3B5/
0x3BE/0x3DC/0x3C0 ligger paa can1.

Status: RPM/gear/regen (0x187) og KL15 (0x3C0) afkodes allerede paa can1 = virker.
12V-batteri (0x3B1) laa KUN i can2 = manglede.

## AENDRING 20: 0x3B1 (12V-batteri) afkodes nu paa can1 (vehicle_vwegolf.cpp)
Tilfoejet 'case 0x3B1:' i IncomingFrameCan1 foer 'case 0x3C0:'.
Saetter ms_v_bat_12v_current og ms_v_bat_12v_voltage.
Verificeret mod log: d[4]=0x84 -> 13.2V (korrekt for 12V-batteri under ladning).
ROLLBACK: fjern den tilfoejede 'case 0x3B1:' blok. Filen er git-tracked.

IKKE tilfoejet (uverificeret e-Up-antagelse, kan vaere forkert):
- 0x3B5 (AC-kompressor): d[0]=0x80 ville saette hvac=ON mens bilen er parkeret = suspekt.
- 0x3DC (handbremse/EPB): giver handbremse=false mens parkeret = suspekt.
- 0x3BE (KL15): redundant, 0x3C0 daekker det allerede paa can1.
Disse afventer verifikation mod kendt tilstand foer de tilfoejes.
