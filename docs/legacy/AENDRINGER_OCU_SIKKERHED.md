# Ændringslog — e-Golf OCU sikkerhedsspærringer

**Dato:** 2026-06-03
**Session:** Claude Opus 4.8
**Anledning:** Bilen døde under kørsel (~14:25 lokal) kort efter geninstallation af modulet
og kunne ikke kontaktes bagefter — heller ikke med OBDeleven.

---

## Diagnose (kort)

Modulets strøm er tappet på **gatewayens (J533) 12V-forsyning**. Server-/log-data viste:

- Modulet sendte fint (12,76 V stabilt, LTE) helt frem til **12:25 UTC = 14:25 lokal**,
  med `speed=14,01 km/h` (frisk, dekodet fra KCAN-frame `0x0FD`) → bilen **kørte**.
- Derefter total tavshed — også den dør-åbning brugeren foretog for at fjerne modulet
  blev aldrig registreret → modulet var dødt mens det stadig sad i bilen.

**Konklusion:** modulet mistede strøm i samme øjeblik bilen døde → den **fælles sikring
på gateway-forsyningen sprang under kørsel** (sandsynligvis en marginal/klemt ledning fra
geninstallationen, fuldført af vibration). En sprungen sikring forklarer også hvorfor en
30-minutters batteri-frakobling ikke hjalp. Selve det at sende klima-beskeder kan ikke
overbelaste en sikring (CAN-TX er milliampere) — problemet er den **delte sikring**.

> Hardware-anbefaling: giv modulet en **dedikeret, sikret 12V** (egen tap fra Kl.30),
> aldrig delt med gatewayen.

Sekundær (separat) risiko fundet i koden: OCU-presence sender NM-frames der **imiterer
andre ECU'er, inkl. gatewayen (`0x1B000010`)** — det kan give NM/adresse-konflikt hvis
det sendes mens bussen er vågen (kørsel). Det forårsagede sandsynligvis ikke *dette*
nedbrud (timingen peger på strøm), men er rettet defensivt nedenfor.

---

## Ændrede filer

### `vehicle_vwegolf.cpp`
- Konstruktør: `can1` registreres nu i **`CAN_MODE_LISTEN`** (var `CAN_MODE_ACTIVE`).
  Bussen sættes kun i ACTIVE under en aktiv OCU-session.

### `vehicle_vwegolf.h`
- Ny privat helper: `bool OcuBlockedByDriveState()`.
- Opdateret sikkerheds-kommentar på OCU-session-blokken.

### `vehicle_vwegolf_charge.cpp`
- **`OcuBlockedByDriveState()`** (ny): true hvis `ms_v_env_on` (KL15) er tændt,
  `ms_v_pos_speed > 0,5`, eller `ms_v_env_gear != 0` (R/D/B). Dvs. fjern-klima/lade er
  kun tilladt mens bilen er **parkeret og slukket**.
- **`OcuStartSession()`**:
  - Afviser at starte hvis `OcuBlockedByDriveState()` (logger + notifikation).
  - **Én session ad gangen (ingen kø)**: mens en aktiveringssekvens er i gang droppes
    ALLE nye forespørgsler (gentagne app-tryk, retries, en anden kommando). Undtaget:
    en HOLD-session (kører allerede bekræftet) og en read-only wakeup kan afløses, så
    man altid kan slukke igen.
  - Sætter `can1` til `CAN_MODE_ACTIVE` kun for sessionens varighed.
- **`OcuStopSession()`**: sætter `can1` tilbage til `CAN_MODE_LISTEN`.
- **`OcuTick()`**: **interlock** — afbryder sessionen og frigiver bussen øjeblikkeligt
  hvis bilen tændes/sættes i gear/begynder at køre midt i en session.
- **`CommandClimateControl` / `CommandStartCharge` / `CommandStopCharge` / `CommandWakeup`**:
  afviser med `Fail` + notifikation hvis `OcuBlockedByDriveState()`.
- **`OcuSendPresence()`**: tilføjet WARNING-kommentar om NM-imitations-risikoen.

### `tests/`
- `mock/mock_ovms.hpp`: tilføjet `canbus::Start(CAN_mode_t, CAN_speed_t)`-stub og
  `OvmsMetric<T>::AsInt()` (manglede; blev aldrig kompileret før, da `AsInt()` kun
  brugtes inde i no-op log-makroer).
- `test_can_decode.cpp`: ny `test_drive_state_guard()` (4 asserts) — verificerer at
  klima/lade afvises ved tænding/fart/gear og accepteres når parkeret.

**Resultat: 43/43 tests passed (native WSL, g++).**

---

## Sikkerhedsmodellen (resultat)

Forsvar i flere lag, så modulet **fysisk ikke kan forstyrre bussen mens du kører**:

1. `can1` er **listen-only** som standard → kan slet ikke sende under kørsel.
2. En session (og dermed ACTIVE-mode) kan kun **startes** mens bilen er parkeret & slukket.
3. Hvis bilen tændes midt i en session → **øjeblikkelig afbrydelse** + tilbage til listen-only.

---

## Ikke ændret (med vilje)

- **NM-frame-indholdet** (de 8 `0x1B0000NN`) er bevaret. Protokol-specen
  (`SOVS/.../EGOLF-PROTOCOL-SPEC.md`) ligger ikke i repoet, så indholdet kan ikke
  verificeres her; drive-guarden gør dem sikre ved at sikre at de kun sendes mens
  bussen sover. Hvis ønsket kan de senere reduceres til kun `0x67` efter test mod spec.

## Tillæg: hvorfor klima-aktivering aldrig virkede (timeout for kort)

Diff mod de beviste SavvyCAN-scripts (`egolf_climate_activate_v3.js`, `egolf_charge_control.js`)
viste at OVMS gengiver protokollen trofast (NM-presence byte-for-byte identisk, READ/WRITE/
ACTIVATE + 100 ms-skema matcher). Den reelle fejl: **OVMS gav op efter 15 s og frigav
NM-presence — som ER keep-alive'en.** Scriptet holder presence i det uendelige, så selv
hvis klima er >15 s om at gå i gang, lykkes det; OVMS trak tæppet væk midt i aktiveringen.

**Rettet i `OcuTick` / `OcuStartSession` / `vehicle_vwegolf.h`:**
- Activate-confirm-timeout hævet fra 15 s → **60 s default, konfigurerbar via `xvg.cc_timeout`
  (15–300 s)**. Presence holdes + activate gensendes hele vinduet.
- Ny **tidlig-exit**: hvis profil-interfacet (`0x17332510`) slet ikke svarer inden ~10 s
  (`VWEG_OCU_T_NORESP`), er presence afvist → giv op straks (hold ikke bussen vågen forgæves).
- Wakeup/read-only-sessionen bruger nu sin egen korte længde (`VWEG_OCU_T_READONLY`, 15 s),
  upåvirket af den længere confirm-timeout.

Tests: 43/43 fortsat grønne.

## Tillæg 2: forrude-varmer (ikke bagrude) + live temperatur

**Navnefix:** OCU-"defrost"-optionen varmer **forruden**, ikke bagruden (bekræftet på bil).
Omdøbt så navnene ikke er misvisende:
- Config-nøgle `xvg.cc_rearheat` → **`xvg.cc_defrost`** (boolean, default `no`).
- Konstanter `VWEG_MODE_CLIMATE_REAR`→`_DEFROST`, `VWEG_REAR_ON/OFF`→`VWEG_DEFROST_ON/OFF`,
  medlem `m_ocu_rear`→`m_ocu_defrost`, samt kommentarer/log-tekster.
- (0x594-læsebitten "rear window heating" er IKKE rørt — det er bilens egen bagrude-status,
  en separat read-only indikator.)

**Live temperatur (idiotsikret):** `xvg.cc_temp` kan nu ændres mens klima kører, men
anvendes KUN når klima kører stabilt (HOLD) — aldrig under opstart:
- `ConfigChanged`-hook: ændres temp mens klima er i HOLD → profilen re-skrives med ny temp.
- HOLD-entry-tjek i `OcuTick`: en temp-ændring lavet *under* opstart anvendes først når
  klima er stabilt (ikke midt i sekvensen).
- Kun for klima (ikke charge), og kun hvis temp faktisk er ændret (konvergerer, ingen loop).

Mock udvidet (`OvmsConfigParam`, `ConfigChanged`, `OvmsMetric::AsInt`). Tests: 43/43.

## Rollback
Alle ændrede firmware-filer er i git (inkl. `vehicle_vwegolf_charge.cpp`, som NU er
git-tracket — den tidligere note om at den ikke var det, er forældet).
`git checkout -- vehicle/OVMS.V3/components/vehicle_vwegolf/` ruller koden tilbage.

## Tillæg 3: NM-presence reduceret til egen node (2026-06-25)

**Session:** Claude Opus 4.8
**Anledning:** Gennemgang af "hvad kan forstyrre komfort-CAN". Følger op på det punkt der
allerede var noteret ovenfor under "Ikke ændret (med vilje)" — NM-frames der imiterer
andre ECU'er (inkl. gatewayens `0x1B000010`) er nu reduceret til kun OCU'ens egen node.

**Fil:** `vehicle_vwegolf_charge.cpp` → `OcuSendPresence()`

**Hvad er ændret:**
- Som standard sendes nu KUN `0x1B000067` (OCU'ens egen node, med klima-PN-bit i byte3).
  En enkelt node der sender sin NM-besked holder partial-network'et vågent; de øvrige ECU'er
  svarer selv med deres egen NM når de vågner. At replaye dem var unødvendigt og netop den
  del der kunne give NM/adresse-konflikt med gatewayen hvis bussen var vågen.
- `nm[]`-arrayet (alle 8 frames) er **uændret** — kun antallet der sendes er gated.

**Rollback (3 måder, lettest først):**
1. **Config (ingen reflash):** `config set xvg ocu_nm_full yes` → gendanner fuld 8-frame replay.
   Brug dette hvis fjern-klima/-ladning ikke længere armerer efter ændringen.
   Tilbage til sikker default: `config set xvg ocu_nm_full no` (eller slet nøglen).
2. **Git:** `git checkout -- vehicle/OVMS.V3/components/vehicle_vwegolf/src/vehicle_vwegolf_charge.cpp`
3. **Manuelt:** i `OcuSendPresence()` sæt `count` tilbage til `sizeof(nm)/sizeof(nm[0])`.

**Ny config-nøgle:** `xvg.ocu_nm_full` (boolean, default `no` = kun egen node).

**Tests:** 43/43 fortsat grønne (native g++).
