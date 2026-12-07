# Klimakontrol & Hardware — VW e-Golf OVMS
**Dato:** 2026-05-28
**Af:** Claude Opus 4.7

Denne fil forklarer hvorfor fjern-klimakontrol (og opladningskontrol) ikke virkede,
hvad jeg har ændret i softwaren for at forsøge at få det til at virke, og hvad du skal
tjekke på hardware-siden.

---

## 1. HVORDAN KLIMAKONTROL VIRKER (teknisk baggrund)

VW e-Golf (og e-Up) bruger en mekanisme kaldet **Profile0** til at styre fjern-opladning
og fjern-klima. Det fungerer sådan her:

1. OVMS udgiver sig for at være bilens **OCU** (Online Connectivity Unit / telematik-modul)
2. OVMS sender et **heartbeat** (0x5A7 + 0x5A9) hvert sekund så bilen tror OCU'en er til stede
3. For at ændre klima/opladning:
   - **Læs** den nuværende Profile0 (sender request på `0x69E`, får svar tilbage)
   - **Skriv** en modificeret Profile0 tilbage (med klima-bit sat)
   - **Aktivér** med en on/off-kommando (`29 58 00 01`)

For at dette virker, skal bilens komfort-CAN (KCAN) være vågen og OCU'en være "registreret".

---

## 2. HVORFOR DET IKKE VIRKEDE — 3 ROD-ÅRSAGER

Jeg sammenlignede din e-Golf-kode med den originale e-Up-kode
(`vehicle_vweup/src/vweup_t26.cpp`) som Profile0 er porteret fra. Der var **tre kritiske
forskelle**:

### Rod-årsag A: Profile0-svar kommer på FORKERT CAN-ID ⚠️ (mest sandsynlig)
- **e-Up:** Sender request på `0x69E`, men modtager svaret på `0x69C`
- **din e-Golf (før):** Sendte request på `0x69E` og lyttede efter svar på `0x69E`

Det betyder, at e-Golf-koden **aldrig så OCU'ens svar**. Profile0-læsningen timeoutede
altid → klimakontrol kunne aldrig gennemføre skrive/aktiver-cyklussen.

Du kan stadig LÆSE klima-status (til/fra), fordi det kommer fra broadcast-frames
(`0x5EA` remote_mode og `0x3B5` AC-kompressor) — IKKE fra Profile0.

**FIX:** Koden lytter nu efter Profile0-svar på BÅDE `0x69C` og `0x69E`.

### Rod-årsag B: OCU-heartbeat manglede "working"-signal
- **e-Up:** Sender `0x5A7` med `data[1]=0x16` og `data[0]=0x60` i et "ramp"-vindue når
  OCU'en laver noget, derefter `0x00` ("klar til at sove")
- **din e-Golf (før):** Sendte `0x5A7` med `data[1]=0x00`, og `data[0]=0x60` kun hvis en
  skjult config-flag var sat

Uden dette signal ignorerer bilen ofte aktiver-kommandoen.

**FIX:** Heartbeat'en matcher nu e-Up: `data[1]=0x16` + et "working"-ramp på `data[0]`.

### Rod-årsag C: Manglende "ring"-deltagelse
- **e-Up:** Deltager i komfort-CAN'ens token-"ring". Når OCU'en bliver kaldt
  (`0x400/0x40C/0x436/0x439` med `d[0]==0x1D`), SKAL den svare på `0x43D`, ellers
  fjerner gatewayen OCU'en fra ringen og Profile0 holder op med at svare.
- **din e-Golf (før):** Ingen ring-håndtering overhovedet.

**FIX:** Ring-protokollen er porteret, men er **slået fra som standard** (opt-in), fordi
e-Golf kan afvige fra e-Up. Slå den til med `config set xvg ring_enable yes`.

---

## 3. SÅDAN TESTER DU (trin for trin)

Efter du har flashet den nye firmware:

### Trin 1 — Aktivér logging og prøv klima
```
config set can log.queuesize 500
can log start vfs crtd /sd/climatetest.crtd 1:5a7 1:5a9 1:69e 1:69c 1:43d 1:400
xvg fold_mirrors          # (valgfrit) tjek at OCU-skrivning overhovedet virker
```
Nu, prøv at tænde klima fra OVMS-appen eller med:
```
climatecontrol on
```
Stop loggen efter ~30 sek:
```
can log stop
```

### Trin 2 — Kig i loggen
Åbn `/sd/climatetest.crtd` og se efter:
- Sender OVMS `0x69E` med `90 04 19 59 27 ...`? (Profile0 read request)
- **Svarer bilen? På hvilket ID — `0x69C` eller `0x69E`?** ← det vigtigste spørgsmål
- Kommer der `0x400`-frames med `d[0]==0x1D`? (ring-poll → så skal ring slås til)

### Trin 3 — Justér efter hvad du ser
- **Hvis bilen svarer på 0x69C:** Så er fix A nok — klima burde nu virke.
- **Hvis du ser 0x400 ring-polls:** Slå ring til: `config set xvg ring_enable yes`,
  vågn bilen igen (`wakeup`), og prøv klima igen.
- **Hvis aktiver-kommandoen ignoreres:** Heartbeat-fixet burde hjælpe. Hvis ikke, prøv
  at slå legacy fra/til: `config set xvg ocu_legacy yes` (gammel opførsel).

### Nye config-indstillinger (alle under `xvg`)
| Config | Default | Betydning |
|---|---|---|
| `ring_enable` | `no` | Slå komfort-CAN ring-deltagelse til (svar på 0x43D) |
| `ocu_legacy` | `no` | Brug gammel heartbeat (data[1]=0) hvis nyt fejler |
| `send_5a9` | `yes` | Send 0x5A9 OCU-frame (var `no` før, nu `yes` som e-Up) |
| `cc_onbat` | `no` | Tillad klima på batteri (uden ladekabel) |
| `cc_temp` | `21` | Klima måltemperatur °C |

---

## 4. HARDWARE — HVAD DU SKAL TJEKKE

### 4.1 ⚠️ VIGTIGST: Har bilen stadig sin originale OCU/telematik?
OVMS udgiver sig for at VÆRE bilens OCU. Det fungerer bedst hvis:
- Bilen **ikke har** en original OCU (mange e-Golf uden "Car-Net"/"We Connect"), ELLER
- Den originale OCU er **fjernet/afmonteret**

**Hvis bilen STADIG har en aktiv original OCU**, vil der være en CAN-adresse-kollision:
to enheder (den ægte OCU + OVMS) sender begge `0x5A7`/`0x43D` heartbeat. Det kan give:
- TX-fejl / bus-kollisioner
- Bilen bliver forvirret og ignorerer Profile0

👉 **Tjek:** Sidder der et telematik-modul i bilen (typisk under passagersædet eller i
bagagerummet)? Hvis ja, og klima stadig ikke virker efter software-fixet, kan det være
nødvendigt at afmontere det — ELLER OVMS skal sættes i en tilstand hvor den kun lytter.

På e-Up-fællesskabet er den normale løsning, at OVMS overtager OCU-pladsen (enten fordi
bilen aldrig havde en, eller fordi den blev fjernet).

### 4.2 Er OVMS koblet på den RIGTIGE CAN-bus?
Profile0/klima-frames (`0x5A7`, `0x69E`, `0x69C`, `0x43D`, `0x400`) ligger ALLE på
**komfort-CAN (KCAN)**. Den skal være på **can1** (ESP32 TWAI) i ACTIVE mode.

Din opsætning (fra koden):
- `can1` = KCAN (komfort) — ACTIVE — D-sub pins 2 (CAN_L) / 7 (CAN_H) ifølge kommentar
- `can2` = FCAN (powertrain) — LISTEN

Du kan LÆSE klima-status, så can1 modtager KCAN. ✅ Men bekræft at OVMS er på det
**samme komfort-CAN-segment hvor OCU'en/gatewayen sidder** — J533-gatewayen forbinder
flere segmenter, og 0x69E/0x69C/0x43D skal være tilgængelige på dit segment.

### 4.3 CAN-transceiver i ACTIVE mode
For at SKRIVE (heartbeat, Profile0) skal can1 være i `CAN_MODE_ACTIVE`. Det er allerede
sat korrekt i koden (linje 56). Transceiverens RS-pin styres af `ESP32CAN_PIN_RS` (GPIO 21
på Lilygo). Hvis du IKKE kan skrive overhovedet (tjek med `xvg fold_mirrors` — folder
spejlene sig?), kan der være et hardware-problem med RS-pin eller transceiver.

### 4.4 Lilygo-board: kun 2 CAN-busser
Dit board (`lilygo_tc_v10.h`) har KUN:
- can1 (ESP32 TWAI)
- can2 (MCP2515 #1)

Der er INGEN can3 (MCP2515 #2 har pins = -1). Den gamle backup-kode brugte `m_can3` til
KCAN — det ville ALDRIG have virket på dette board. Den nuværende kode (can1 = KCAN) er
korrekt for Lilygo. ✅

---

## 5. HVIS DET STADIG IKKE VIRKER

Profile0-klima er notorisk svært (selv på e-Up "virker det ikke altid"). Hvis software-
fixene ikke er nok, så er den mest værdifulde ting du kan gøre:

**Tag en CAN-log mens du betjener klima FRA BILENS EGEN APP / nøgle** (hvis bilen har
fjern-klima fra fabrikken), og sammenlign med hvad OVMS sender. Det viser den præcise
frame-sekvens bilen forventer.

Send mig gerne loggen, så kan jeg analysere den præcise protokol for netop din e-Golf.

---

## 6. ROLLBACK AF KLIMA-ÆNDRINGER

Hvis klima-ændringerne giver problemer (fx bus-kollisioner), kan du:

**Hurtig deaktivering uden at flashe ny firmware:**
```
config set xvg ocu_legacy yes      # tilbage til gammel heartbeat
config set xvg ring_enable no       # ring slået fra (er allerede default)
config set xvg send_5a9 no           # tilbage til gammel 0x5A9-opførsel
```
Dette bringer dig tæt på den oprindelige opførsel uden at rulle kode tilbage.

**Fuld kode-rollback:** Se AENDRINGER.md.
