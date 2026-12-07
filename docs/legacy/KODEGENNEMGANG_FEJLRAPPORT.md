# Kodegennemgang & Fejlrapport — OVMS3 e-Golf
**Dato:** 2026-05-28
**Reviewer:** Claude Opus 4.7
**Omfang:** vehicle_vwegolf, CAN-bus framework, CAN logging, vehicle base-klasse

---

## STATUS: INGEN KODE ER ÆNDRET

Denne fil er en analyse-rapport. Hvis du ønsker, at jeg laver rettelser, skal du sige til hvilke punkter (kun #1 er en reel regression — resten er forbedringer / robusthed).

---

## 1. KRITISKE FEJL — bør rettes

### 1.1 ⚠️ REGRESSION: Forkert bit for "locked" status
**Fil:** `vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.cpp:284`

**Backup (.bu) version:**
```cpp
StdMetrics.ms_v_env_locked->SetValue((d[2] & 0x2) >> 1);
```

**Nuværende version:**
```cpp
StandardMetrics.ms_v_env_locked->SetValue(d[2] & 0x1);
```

**Problem:** Kommentaren over linjen siger:
```
// d[2] bit 1: locked externally.
```
Bit 1 = mask 0x2, men koden læser nu mask 0x1 (= bit 0). Logsætningen lige under bruger stadig `(d[2] & 0x2) >> 1` — så koden og loggen er uenige.

**Konsekvens:** Bilens lås-status er forkert. Det vil fejlrapportere låst/ulåst bil.

**Anbefalet fix:**
```cpp
StandardMetrics.ms_v_env_locked->SetValue((d[2] & 0x2) >> 1);
```

---

## 2. CANBUS LOGGING PROBLEMER — direkte relevant for dit problem

### 2.1 ⚠️ Ingen `fflush()` i CAN VFS-logger
**Fil:** `vehicle/OVMS.V3/components/can/src/canlog_vfs.cpp:119`

```cpp
void canlog_vfs_conn::OutputMsg(CAN_log_message_t& msg, std::string &result)
  {
  ...
  fwrite(result.c_str(),result.length(),1,m_file);  // <-- ingen fflush!
  ...
  }
```

**Problem:**
1. `fwrite` skriver til stdio-bufferen. Hvis enheden mister strøm eller SD-kortet fjernes, mister du de sidste sekunder af logging.
2. Højere `fwrite`-frekvens kan blokere uden flush — stdio bufferen er kun ~1KB og bliver først tømt når den er fuld.

**Anbefalet fix:** Tilføj `fflush(m_file)` periodisk (fx hver 100 beskeder eller hvert sekund). En sikker mellemvej:
```cpp
fwrite(result.c_str(),result.length(),1,m_file);
m_file_size += result.length();
if ((m_msgcount % 100) == 0) fflush(m_file);
```

### 2.2 ⚠️ Race condition i `OutputMsg`/`Close`
**Fil:** `vehicle/OVMS.V3/components/can/src/canlog_vfs.cpp:107-122`

`OutputMsg` (kaldes fra logger-task) accesser `m_file` uden mutex. `Close()` (kaldes fra command-task) kan lukke `m_file` mens `OutputMsg` skriver. Resultat: undefined behavior (typisk en hård crash).

`OvmsRecMutexLock lock(&m_cmmutex);` er korrekt taget i `Open()` og `Close()`, men `OutputMsg` har ingen lås.

**Konsekvens:** Hvis du laver `can log stop` mens der kommer mange CAN-frames ind, kan firmwaren crashe.

**Anbefalet fix:** `OvmsRecMutexLock lock(&m_logger->m_cmmutex);` i toppen af `OutputMsg`.

### 2.3 ⚠️ Lille CAN RX-queue (default 60)
**Fil:** `vehicle/OVMS.V3/sdkconfig:623`

```
CONFIG_OVMS_HW_CAN_RX_QUEUE_SIZE=60
```

**Problem:** Ved 500 kbps på to busser kan op til ~6000 frames/sek nå indgangs-køen. Når køen er fuld, dropper frames i `xQueueSendFromISR`. Dette tæller op i `m_status.rxbuf_overflow`.

**Konsekvens:** Hvis logging er aktivt, og logger-task hænger på `fwrite` (langsom SD), kan CAN RX-queue overflow → mistede frames i loggen.

**Anbefalet:** Forøg `CONFIG_OVMS_HW_CAN_RX_QUEUE_SIZE` til 200-300 hvis du logger meget. Gøres via `make menuconfig` eller direkte i sdkconfig.

### 2.4 ⚠️ Lille canlog message-queue (default 100)
**Fil:** `vehicle/OVMS.V3/components/can/src/canlog.cpp:364`

```cpp
int queuesize = MyConfig.GetParamValueInt(CAN_PARAM, "log.queuesize", 100);
m_queue = xQueueCreate(queuesize, sizeof(CAN_log_message_t));
```

**Problem:** Ved høj CAN-aktivitet og langsom SD-kort fyldes denne på 33-100ms. Drop tæller op i `m_dropcount` men reporteres ikke som fejl.

**Anbefalet:** Sæt `can log.queuesize = 500` via config:
```
config set can log.queuesize 500
```
(NB: kræver hukommelse — 500 * ~64 bytes = 32 KB).

### 2.5 Ingen drop-logning ved fuld kø
Tag et kig på `canlog::LogFrame` (`canlog.cpp:618`):
```cpp
if (xQueueSend(m_queue, &msg, 0) != pdTRUE) m_dropcount++;
```
Drop er stille. Hvis du ofte ser mangler i logfilen, så tjek `can log status` og kig efter `Dropped:` tællere.

---

## 3. e-GOLF SPECIFIKKE PROBLEMER

### 3.1 ⚠️ Race conditions på Profile0 state machine
**Filer:** `vehicle_vwegolf.cpp`, `vehicle_vwegolf_charge.cpp`

`m_p0_state`, `m_p0_idx`, `m_p0_buf[]` osv. accesseres fra mindst 3 forskellige task-kontekster:

1. **OvmsEvents-task** (kalder `Ticker1` via `VehicleTicker1`)
2. **OvmsVehicle-task** (kalder `IncomingFrameCan1` ved CAN frames)
3. **FreeRTOS timer-task** (kalder `P0TimerCallback`)
4. **Command-task** (kalder `CommandStartCharge` mv. som blokerer på semaphores)

Eksempel race i `P0StartOp`:
```cpp
if (m_p0_state != VWG_P0_IDLE) {
    ESP_LOGW(TAG, "P0StartOp: busy");
    return;
}
m_p0_key = key;    // <-- TimerCallback kan ændre m_p0_state mellem check og assign
m_p0_val = val;
```

**Konsekvens:** Sjælden men reel: kan resultere i hængte state machines eller misforståelse af incoming frames.

**Anbefalet fix:** Tilføj en mutex omkring state-mutationer. Mindst kritisk overgangspunkt:
```cpp
SemaphoreHandle_t m_p0_mutex = xSemaphoreCreateMutex();
// alle P0-funktioner: xSemaphoreTake(m_p0_mutex, ...); ... xSemaphoreGive(...);
```

Eller hold styringen single-threaded: lad kun Ticker1 starte/styre operations, og lad ikke commands blokere men returnér straks.

### 3.2 ⚠️ `CommandClimateControl` deaktiverer charge-bit
**Fil:** `vehicle_vwegolf_charge.cpp:577-588`

```cpp
OvmsVehicleVWeGolf::CommandClimateControl(bool on) {
    ...
    int mode = cc_onbat ? 6 : 2;   // climate-only modes
    if (on && StandardMetrics.ms_v_charge_inprogress->AsBool()) mode += 1;
    ...
}
```

**Problem:** Når `on=false` (slå klima fra), bliver `mode = 2` (kun klima-bit). Hvis bilen er ved at lade, bliver bit 0 (charge) ikke tilføjet, så Profile0 vil potentielt også stoppe ladningen.

**Anbefalet fix:**
```cpp
int mode = cc_onbat ? 6 : 2;
if (StandardMetrics.ms_v_charge_inprogress->AsBool()) mode += 1;  // behold charge-bit
```

### 3.3 Variable-Length Arrays (VLAs)
**Fil:** `vehicle_vwegolf.cpp:766, 812`

```cpp
uint8_t length = 8;
uint8_t data[length];   // VLA — ikke standard C++
```

Det virker i GCC men er ikke standard C++. Anbefalet:
```cpp
constexpr uint8_t length = 8;
uint8_t data[8];        // eller direkte
```

### 3.4 `vTaskDelay` i `SendOcuHeartbeat`
**Fil:** `vehicle_vwegolf.cpp:891`

```cpp
comfBus->WriteStandard(0x5A7, length, data);
...
vTaskDelay(pdMS_TO_TICKS(50));   // blokerer events-task i 50ms
```

`SendOcuHeartbeat()` kaldes fra `Ticker1()` som kører på events-task. 50ms ventetid per sekund holder events-task i 5% af tiden, hvilket kan forsinke andre tickers og hændelser.

**Anbefalet:** Fjern `vTaskDelay(50)` — det er ubrugeligt efter `WriteStandard` (frame er allerede afsendt eller i kø).

### 3.5 5 hurtige WriteStandard i `P0Write` uden tjek
**Fil:** `vehicle_vwegolf_charge.cpp:279-313`

```cpp
m_can1->WriteStandard(0x69E, 8, d);  // header
m_can1->WriteStandard(0x69E, 8, d);  // D0
m_can1->WriteStandard(0x69E, 8, d);  // D1
m_can1->WriteStandard(0x69E, 8, d);  // D2
m_can1->WriteStandard(0x69E, 8, d);  // D3
```

Returværdier ignoreres. Hvis TX-køen er fuld, dropper frames silently. Det betyder, at Profile0-skrivningen kan blive ufuldstændig uden indikation, hvilket forklarer hvorfor charge/climate-control fejler intermittent.

**Anbefalet fix:** Brug `maxqueuewait > 0` og tjek returværdi:
```cpp
if (m_can1->WriteStandard(0x69E, 8, d, pdMS_TO_TICKS(20)) != ESP_OK) {
    ESP_LOGW(TAG, "P0Write: header write failed");
    return;
}
```

### 3.6 Inkonsistent header-kommentar
**Fil:** `vehicle_vwegolf.cpp:7-11`

Header siger "single-bus operation on can1" og "zbchristian-style OVMS board", men:
- Koden registrerer BÅDE can1 og can2.
- `sdkconfig` peger på `lilygo_tc_v10.h`, ikke zbchristian.

Det er forvirrende men ikke en bug. Bør opdateres for klarhed.

### 3.7 `m_can3` ikke længere brugt — men hardware-init prøver stadig
**Fil:** `vehicle/OVMS.V3/main/ovms_peripherals.cpp:172`

```cpp
m_mcp2515_2 = new mcp2515("can3", m_spibus, VSPI_HOST, 10000000,
                          VSPI_PIN_MCP2515_2_CS,  // = -1 på Lilygo!
                          VSPI_PIN_MCP2515_2_INT); // = -1 på Lilygo!
```

På Lilygo har CS og INT-pinden begge værdien -1. Det betyder, at MCP2515 #2 stadig oprettes som device, men dets ISR-registrering på pin -1 vil sandsynligvis fejle stille. Dette er en pre-eksisterende ufejl i frameworken.

**Konsekvens:** Hvis nogen prøver at bruge `can3` (fx fra CLI), kan det føre til crash.

**Anbefalet:** Kun ved skift af hardware-konfiguration relevant.

### 3.8 0x594 max-charging-power beregnes men aldrig brugt
**Fil:** `vehicle_vwegolf.cpp:332-335`

```cpp
tmp_u16 = ((uint16_t)(d[3] & 0xc0) >> 6) | ((uint16_t)(d[4] & 0x7f) << 2) | 0;
tmp_u16 = (uint16_t)tmp_u16;
tmp_u16 = (((int16_t)tmp_u16) * 50);  // maximum charging power
// ... aldrig sat i metric
```

Død kode. Bør enten sættes i `ms_v_charge_climit` eller fjernes.

### 3.9 Lambda-handlers returnerer void hvor int forventes
**Fil:** `vehicle_vwegolf.cpp:70-75`

```cpp
cmd_vweg->RegisterCommand("offline", "Stop sending OCU keepalive", [this](...) {
    m_is_control_active = false;
    ESP_LOGI(TAG, "OCU keepalive stopped");
});
```

Den variadic lambda `[this](...)` matcher pga. compiler-magic, men er fragile. Bør gives korrekt signatur:
```cpp
[this](int, OvmsWriter*, OvmsCommand*, int, const char* const*) {
    m_is_control_active = false;
    ESP_LOGI(TAG, "OCU keepalive stopped");
}
```

---

## 4. ANDRE OBSERVATIONER (lavere prioritet)

### 4.1 Backup-fil i source tree
**Fil:** `vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf.cpp.bu`

`CMakeLists.txt` inkluderer kun `.cpp` filer, så `.bu` kompileres ikke. Men det kan være forvirrende. Overvej at flytte til `archive/` eller fjerne (du har stadig Git-historikken).

Tilsvarende: `vehicle_vwegolf.cpp:Zone.Identifier` (Windows alternate data stream — skadefri men unødvendig).

### 4.2 OVMS3.zip:Zone.Identifier i projekt-rod
Samme Windows-artefakt. Kan slettes.

### 4.3 0x6B5 air_sensor ikke gemt som metric
**Fil:** `vehicle_vwegolf.cpp:613-614`

```cpp
tmp_u16 = ((uint16_t)(d[2])) | ((uint16_t)(d[3] & 0x3) << 8);
ESP_LOGV(TAG, "0x06B5 air_sensor=%.1f°C", ((float)tmp_u16) * 0.1F - 40.0F);
```

Air-sensor temperaturen beregnes men kun logges — kunne gemmes i `ms_v_env_temp` (omendskønt der allerede er en udvendig temp fra 0x6B7).

### 4.4 P0 byte 16/24/32/40 springes over i write-back
**Fil:** `vehicle_vwegolf_charge.cpp:288, 299, 306, 312`

I `P0Write` skriver vi tilbage med bytes som hopper over offsets 16, 24, 32, 40 — de er headerbytes fra det modtagne multi-frame data. Det ser korrekt ud, men det er ikke dokumenteret i koden hvorfor. Kunne være en kommentar værd.

### 4.5 `m_p0_buf[16]` (mode-bytes ud over byte 11)
Profile0 byte map angiver kun [11]=mode, [13]=current, [14]=minSoC, [25]=temp. Hvad er der i bytes 8, 9, 10, 12, 15, 16-24 mv.? Hvis e-Golf har andet layout end e-Up, kan write-back ødelægge data. Bør verificeres med rigtig hardware.

---

## 5. ARKITEKTONISKE BEKYMRINGER

### 5.1 KCAN ACTIVE mode kan generere TX-fejl
Du ændrede fra (backup) FCAN=active + KCAN=active (?) til KCAN=active + FCAN=listen. Det er den rigtige beslutning — ESP32 TWAI i ACTIVE mode på en bus med native ECUs giver "ECC TX-direction errors" som backup-kommentaren beskrev.

Men: Hvis du oplever de ECC-fejl IGEN på KCAN nu, så betyder det at OCU-frame retransmissions kommer ud af synk med bus-timing. Tjek `can can1 status` for `ecc != 0`.

### 5.2 Timer-callback kører i timer-task med begrænset stack
`xTimerCreate` opretter ikke et nyt task — alle timere deler den ene FreeRTOS timer-task. Hvis `P0TimerCallback` blokerer (fx kalder noget der venter på en semaphore), så blokerer ALLE timere i systemet.

Heldigvis ser `P0TimerCallback` ikke ud til at blokere, men den kalder `P0Activate`, `P0Request`, `xSemaphoreGive` — bør forblive non-blocking.

### 5.3 Watchdog overvejelser
OvmsEvents-task har watchdog. Hvis `Ticker1` (=> `P0Request` => `xTimerStart`) bruger mere end ~3-5 sekunder i alt, kan watchdog'en trigge. Det ses ikke som sandsynligt med den nuværende kode, men bør holdes for øje.

---

## 6. PRIORITERET HANDLINGSLISTE

**Skal-rettes (kritisk):**
1. ✅ #1.1: Locked-bit regression (`d[2] & 0x1` → `(d[2] & 0x2) >> 1`)

**Bør-rettes (CAN-logging stabilitet — DIT PROBLEM):**
2. ✅ #2.1: `fflush` i canlog_vfs (eller periodisk)
3. ✅ #2.2: Mutex i `canlog_vfs_conn::OutputMsg`
4. ✅ #2.3: Forøg CAN_RX_QUEUE_SIZE til 200+ i sdkconfig
5. ✅ #2.4: Forøg canlog queue til 500 via config

**Burde-rettes (robusthed):**
6. #3.2: `CommandClimateControl` — bevar charge-bit
7. #3.4: Fjern `vTaskDelay(50)` i `SendOcuHeartbeat`
8. #3.5: Tjek returværdi af `WriteStandard` i `P0Write`

**Kan-rettes (kvalitet):**
9. #3.1: Mutex omkring P0-state
10. #3.3: VLA → fast størrelse
11. #3.6: Opdatér header-kommentar
12. #3.9: Korrekt lambda-signatur
13. #4.1-4.2: Ryd op i backup/zone-filer

---

## 7. VEDR. ÆNDRINGSLOG

Hvis du beder mig om at lave ændringerne, vil jeg dokumentere hver enkelt ændring i en separat fil (`AENDRINGER.md`) med:
- Filnavn + linjenummer
- Originalkode (kan bruges til rollback)
- Ny kode
- Begrundelse

Jeg har IKKE lavet nogen kodeændringer endnu — kun denne analyse.
