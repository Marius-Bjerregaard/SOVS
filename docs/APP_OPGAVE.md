# Opgave til app-agenterne: tilpas SOVS-apps til ny firmware (SOVS-firmware / `VWEGS`)

Gælder iOS-appen (`SOVS/`), widgets (`SOVSWidget/`), notifikationsudvidelsen
(`SOVSNotificationService/`) og macOS-appen (`macOS/SOVSOSX/`, `macOS/Shared/`)
i `/Users/marius/Desktop/Apps/Apps/SOVS`.

## Baggrund

Modulets firmware er skiftet fra Marius' egen fork (`OVMS3`) til **officiel OVMS**
med et tyndt ekstra lag ovenpå (repo `Marius-Bjerregaard/SOVS`, privat,
køretøjstype `VWEGS`). Officiel OVMS styrer nu klima, ladning, ladestrøm, bilens
egne afgangstimere og ladeprofiler. Laget tilføjer kun det, officiel OVMS ikke
har. Derfor er nogle metrics, config-nøgler og notifikationsnavne ændret.

MQTT-opbygningen er uændret: metrics på `{root}/metric/...` (punktum i metric-navnet
bliver til `/`), kommandoer på `{root}/client/{clientid}/command/{id}`, svar på
`.../response/{id}`, notifikationer på `{root}/notify/{type}/{subtype}`.

**Vigtigt:** Appen må ikke gå i stykker mod den gamle firmware under overgangen.
Ukendte/manglende metrics skal bare give tom visning, ikke fejl.

---

## 1. Uændret (rør det ikke)

| Ting | Navn |
|---|---|
| Kommandosvar | `xvg/v/cmd/result` = `<seq>:<op>:<target>:<result>[:<reason>]`, `xvg/v/cmd/ready` |
| Klima-slut | `xvg/cc/end` (UTC epoch sekunder, `0` = ingen) |
| Klima-varighed | `xvg/cc/duration` = `<timer>|<manuel>` minutter (se punkt 4 om `<timer>`) |
| Hold-varm | metric `xvg/cc/stop` = `<on|off>|<min>|<vinduer>|<steder>`; config `cc_stop_on`, `cc_stop_dur`, `cc_stop_windows`, `cc_stop_places`, `cc_stop_mindrive`, `cc_stop_maxdrive` (15 min), `cc_stop_tempdiff` (5 °C), `cc_stop_req` |
| Billig-opladning | config `chg_plan` (`<start>-<slut>,...` epoch UTC), metric `xvg/c/plan` = `none|charge|pause` |
| Påmindelser | config `warn_unlock_min`, `warn_plug_min`, `warn_window_min` |
| Manuel klima-varighed | config `cc_dur_manual` |
| Min. batteri uden kabel | config `cc_timer_minsoc` (bruges nu af hold-varm og automatisk klima-genstart) |
| Energi/12 V/ur | `xvg/b/energy` (kWh tilbage), `xvg/b/12v` (V), `xvg/m/localtime` |
| Kommandoer | `climatecontrol on|off`, `charge start|stop`, `charge current <A>`, `wakeup`, `stat`, `config set xvg <nøgle> <værdi>`, `config rm xvg <nøgle>`, `config list xvg` |
| Events | `xvg.climate.on` / `xvg.climate.off` |

`<op>` er stadig `climate | charge | climit | wakeup`, `<result>` stadig
`busy | ok | failed | refused`.

## 2. Kommandosvar: årsager (`<reason>`)

Firmwaren sender nu kun disse årsager:
`driving`, `noplug`, `busy`, `climate`, `timeout`, `wakelimit`, `cancelled`.

- **Ny:** `climate` (kun ved `charge:off:refused:climate`). Tilføj tekst i
  `commandFailureText` (iOS `OVMSManager+Commands.swift`, macOS tilsvarende):
  dansk "Sluk klimaet først – ladningen kan ikke stoppes, mens klimaet kører",
  engelsk "Turn the climate off first – charging cannot be stopped while it runs".
- **Sendes ikke længere:** `low12v`, `noresp`, `socstop`, `nosoc`, `notapplied`,
  `noprofile`, `unconfirmed`. Lad teksterne blive (gammel firmware), men ingen
  logik må afhænge af dem.
- `climit`: `<target>` i det endelige svar er den værdi, bilen faktisk tog
  (fx bedt om 8, svar `climit:10:ok`). Vis den værdi.

## 3. Ladestrøm

Mulighederne er **5, 10, 13 og 16 A**, og 16 A er maks (bilens lader kan ikke
mere). Behold `presets = [5, 10, 13, 16]` og send `charge current <A>` som i dag.

Det nye er, hvordan 16 A ser ud på vej tilbage: bilen kender kun 5, 10, 13 og
"Maks", og "Maks" hedder 32 i bilens egne data.

- `xvg/v/cmd/result` svarer `climit:16:ok` (firmwaren oversætter selv).
- **`v/c/climit` viser 32, når bilen står på 16 A.** Alle steder, der viser eller
  sammenligner `v/c/climit` (iOS `ContentView+Sheets.swift`, `OVMSManager`,
  macOS `CarManager.swift`, widgets), skal regne alt over 16 som 16:
  `min(climit, 16)`. Ellers står der "32 A", og 16-knappen bliver aldrig markeret.
- Vis aldrig "32 A" og tilbyd ikke 32 som valg.
- Andre værdier rundes af bilen til nærmeste trin (fx 8 bliver til 10).

## 4. Afgangstimere: nu bilens egne (største ændring)

Firmwarens to egne timere er **fjernet**. Bilen har selv 3 afgangstimere og
3 ladesteder ("profiler"), og de styres med kommandoer.

**Fjernet (slet brugen):**
- Metrics `xvg/cc/timer`, `xvg/cc/timer2`, `xvg/cc/timeropt`.
- Config `cc_timer_on`, `cc_timer_time`, `cc_timer_days`, `cc_timer2_on`,
  `cc_timer2_time`, `cc_timer2_days`, `cc_timer_ready`, `cc_dur_timer`.
  (`xvg/cc/duration` sender stadig `<timer>|<manuel>`, men `<timer>` har ingen
  virkning. Fjern indstillingen "klima-varighed for timer" fra UI.)

**Nyt: kommandoer (sendes som alle andre kommandoer, svaret er tekst):**

| Kommando | Virkning |
|---|---|
| `xvg charge timer list` | Læser de 3 timere fra bilen |
| `xvg charge timer set <1-3> <HH:MM> <dage> <profil 1-3>` | Sætter og aktiverer en gentagende timer |
| `xvg charge timer enable <1-3>` / `disable <1-3>` | Tænd/sluk en timer |
| `xvg windowheat on|off [both|front|rear]` | Rudevarme ved forvarmning (afløser `xvg charge profile set 0 fw on|off`) |
| `xvg charge profile list` | Læser profilerne (0 = bilens generelle "Optionen", 1-3 = ladesteder) |
| `xvg charge profile set <1-3> flags <charge|climate|both> soc <0-100> current <5|10|13|32>` (her er 32 = 16 A/maks; vis det som 16) | Ændrer et ladested (felterne kan sendes enkeltvis) |

Fjernet i officiel OVMS (december 2026): `xvg charge timer clear`, profil 0 på en
timer og `xvg charge profile set 0 fw`. Brug `disable`, profil 1-3 og `xvg windowheat`.

`<dage>`: `daily`, `mon-fri`, `weekends` eller liste som `mon,wed,fri`.

Svar på `xvg charge timer list` (fast bredde, parse linjerne der starter med
to mellemrum og et ciffer):

```
Reading departure timers from the vehicle (waking it if asleep)...
Departure timers:
  #  En   Time   Days                Profile
  1  on   07:30  Mon-Fri             1
  2  off  09:00  Sat,Sun             2
  3  off  (no record read)
Profile = the bound charge location (see 'xvg charge profile list'); it supplies the
target SoC / current / temperature the timer charges or climatises to.
```

- `En`: `on`, `off` eller `?` (ukendt). `Days`: `daily`, `Mon-Fri`, `Sat,Sun`,
  liste `Mon,Wed,Fri`, `(none)` eller `once` (evt. efterfulgt af dato `DD.MM.20YY`).
- Forslag til regex pr. linje:
  `^\s+(\d)\s+(on|off|\?)\s+(\d\d):(\d\d)\s+(.+?)\s+(\d)\s*$`

Svar på `xvg charge profile list`:

```
Reading charge profiles from the vehicle (waking it if asleep)...
Charge profiles (4):
  #  Name              Op    Flags           MaxA  MinSoC  TgtSoC  Temp
  0  (unnamed)         0x05  chg bat fw      13A   -       -       21.0C
  1  Hjemme            0x03  chg cli         32A   -       80%     -
```

- `Flags`: `chg` = lader, `cli` = klima, `bat` = klima på batteri, `fw` = forrude-varme.
  `-` betyder "ikke sat".

**Fejlsvar, der skal vises som en kort besked og give mulighed for at prøve igen:**
linjer der indeholder `unavailable — another command is in progress`,
`Timed out waiting for the vehicle.`, eller starter med `Usage:` / `Slot must be` /
`Profile must be` / `Time must be` / `Days must be`.
Succes: `Timer N set and enabled.`, `Timer N enabled.`, `Timer N disabled.`,
`Profile N updated.`

**Regler for UI'et (`DepartureTimerView.swift`, `OVMSManager+Commands.swift`,
macOS `CarManager.swift`):**
1. Vis 3 timere i stedet for 2. Hver timer har: til/fra, tid, dage, ladested (1-3).
2. Hvert ladested har: lad / klima / begge, mål-batteri i %, ladestrøm.
   En "afgangstimer med klima" er altså en timer bundet til et ladested med
   `flags both` (eller `climate`).
3. Tiden er **afgangstidspunktet**; bilen regner selv ud, hvornår den starter.
   Fjern "klar til afgang"-kontakten (`cc_timer_ready`).
4. Hver kommando vækker bilen og tager typisk 5-20 sekunder. Vis ventetilstand,
   send kun én ad gangen, og hent **ikke** listen automatisk i baggrunden: kun
   når brugeren åbner timer-siden eller trykker "Opdater", og efter en ændring.
   Gem det sidst læste lokalt og vis det med tidspunkt.
5. Efter `timer set` med et ladested uden mål-batteri lader bilen til 100 %.

## 5. Ladegrænse (mål-batteri)

Firmwarens egen ladegrænse er **fjernet**: metric `xvg/c/socstop` og config
`chg_socstop` findes ikke mere. Mål-batteri er nu `soc` på bilens ladested
(punkt 4). `charge start` fra appen lader med bilens generelle indstilling
(profil 0), som ikke har nogen grænse, dvs. til 100 %.

- Fjern ladegrænse-vælgeren, der sender `config set xvg chg_socstop` (iOS
  `ContentView+Sheets.swift`, `OVMSManager+Commands.swift`; macOS `CarManager.swift`),
  og flyt valget ind under ladested (`xvg charge profile set <n> soc <x>`).
- Fjern al brug af `chargeSocStop` fra `xvg/c/socstop`.

## 6. Klima-temperatur og forrude

Config `cc_temp` og `cc_defrost` bruges ikke mere. Temperaturen og forrude-varme
ligger i bilen (profil 0).

| Før | Nu |
|---|---|
| `config set xvg cc_temp <t>` | `xvg charge profile set 0 temp <t>` (15.5 til 30.0, halve grader) |
| `config set xvg cc_defrost <...>` | `xvg windowheat on` / `off` |
| Læs `cc_temp` fra `config list xvg` | Læs metric `v/e/cabinsetpoint` (bilens gemte værdi) |
| Læs `cc_defrost` | `fw` i `Flags` for profil 0 i `xvg charge profile list` |

- Kommandoen vækker bilen og tager nogle sekunder. Behold debounce, og send
  den **kun** når brugeren har ændret værdien (ikke ved hver klima-start).
- Ved "tænd klima med ny temperatur": send først profil-kommandoen, vent på
  `Profile 0 updated.`, send derefter `climatecontrol on`.
- Forrude-varmen tænder kun, når det er under 4 °C ude (bilens egen regel).
- Widgets (`OVMSManager+Widget.swift`): brug `v/e/cabinsetpoint` i stedet for `cc_temp`.

## 7. Batteri-kapacitet

`v/b/capacity` betyder nu **kWh tilbage** (samme som `xvg/b/energy`) i officiel OVMS.

- Fuld brugbar kapacitet læses i stedet fra den nye metric **`xvg/b/capacity`** (kWh).
  Ret `usableCapacityKWh` til at bruge `xvg/b/capacity` (iOS `OVMSManager+MQTT.swift`,
  macOS `CarManager.swift`).
- `v/b/soh` og `v/c/kwh` sendes som før.
- `v/b/12v/v` kommer fra en indgang, der ikke er forbundet på dette modul. Brug
  altid `xvg/b/12v`, når den findes (som i dag), og vis ikke `v/b/12v/v` alene.

## 8. Fjernede metrics (slet brugen, hvis den findes)

`xvg/bap/rx`, `xvg/c/dc/current`, `xvg/c/plug`, `xvg/c/socstop`, `xvg/cc/timer`,
`xvg/cc/timer2`, `xvg/cc/timeropt`, `xvg/dbg/charge`, `xvg/dbg/clima`,
`xvg/v/b/power/max`, `xvg/v/mot/regenbrake/level`.

Erstatninger: rekuperation = `xvg/v/recup` (heltal, -1 = ukendt); kabel i =
`v/d/cp` (uændret); se også punkt 9.

## 9. Nye metrics fra officiel OVMS (kan vises, valgfrit)

| Metric | Indhold |
|---|---|
| `xvg/v/d/lock/fl`, `fr`, `rl`, `rr` | Hver dørs lås (yes/no) |
| `xvg/v/d/window/fl`, `fr`, `rl`, `rr` | Rude åben i % (-1 = ukendt) |
| `xvg/v/c/plug/state`, `supply`, `lock`, `lockerror` | Stik, strøm på, stik-lås (tekst) |
| `xvg/v/c/bcu/state`, `mode`, `remaining`, `startreason` | Bilens lade-status, minutter tilbage, hvad der startede ladningen |
| `xvg/v/env/climate/state` | `idle`, `running`, `completed`, `aborted: <årsag>` |
| `xvg/v/env/climate/mode`, `heaters` | `heating`/`cooling`/`defrost`..., aktive varmere |
| `xvg/v/env/heated_front_window`, `heated_rear_window` | Rude-varme kører (yes/no) |
| `xvg/v/e/sidelights` | Positionslys |
| `xvg/b/capacity` | Fuld brugbar kapacitet (kWh) |

Anbefalet: vis `aborted: <årsag>` fra `xvg/v/env/climate/state` og
`xvg/v/c/bcu/state` som forklaring, når klima eller ladning stopper af sig selv.

## 10. Notifikationer

Undertyperne (sidste del af `notify/<type>/<subtype>`) er ændret:

| Før | Nu |
|---|---|
| `Climate control` | `xvg.climate` |
| `Charging`, `Charge control` | `xvg.charge` |
| `Lock` | `xvg.lock` |

- macOS `CarManager.swift` (ca. linje 1126-1146): `isChargeTopic` skal også
  være sand for `xvg.charge`; titler for `xvg.climate` = "Klima", `xvg.lock` = "Lås".
- iOS og `SOVSNotificationService`: alle steder, der sammenligner med de gamle
  navne, skal også acceptere de nye. Behold de gamle, til den gamle firmware er væk.
- Teksterne er engelske og kommer fra modulet, fx "The car has been left unlocked
  for 10 min", "Plugged in but not charging (battery 55%)", "Short stop: keeping
  the climate on for 10 min", "Cheap hours: charging starts", "Waiting for cheaper
  hours: charging paused", "Auto-stop after N min", "Climate stopped before the
  chosen time (restart failed)". Hvis appen oversætter efter tekst, så tilføj dem.

## 11. Config-nøgler der ikke findes mere (fjern skrivning og læsning)

`cc_temp`, `cc_defrost`, `cc_onbat`, `cc_maxrun`, `cc_timeout`, `cc_dur_timer`,
alle `cc_timer_*` og `cc_timer2_*` undtagen `cc_timer_minsoc`, `chg_socstop`,
`chg_minsoc`, `ocu_min12v`, `ocu_nm_full`, `bat_isign`.
(`fcan`, `ac_eff` og `ac_voltage` er tilbage siden 2026-12-08: FCAN-lytning og
AC-estimatet af `v/c/current`.)

12 V-vagten er fjernet (modulet har hardware-beskyttelse). Fjern UI for
`ocu_min12v`, hvis det findes.

## 12. macOS: "Flash modul"

- Standard-repo i `FlasherModel.swift` (`flasherRepo`) sættes til
  `Marius-Bjerregaard/SOVS`, når der ikke er gemt noget.
- Repoet er **privat**: der skal bruges et GitHub-token (fine-grained, kun
  læseadgang til "Contents" på det ene repo). Feltet findes allerede (`token`).
  Gem det i nøgleringen, ikke i UserDefaults, og vis en tydelig fejl ved 401/404
  ("Mangler adgang: indsæt et GitHub-token").
- Ved download af filer fra et privat repo skal filen hentes via API-adressen
  (`assets/<id>` med `Accept: application/octet-stream` og token), ikke via
  `browser_download_url`.
- Release-filerne er uændrede: `bootloader.bin` (0x1000), `partitions.bin`
  (0x8000), `ovms3.bin` (0x10000), `manifest.json`.
- Fjern Gitea-adressen fra eksempler og hjælpetekster.

## 13. Dokumentation

- Opdater `MQTT_TOPICS.md` med punkt 1, 8 og 9.
- Opdater `CLAUDE.md` (iOS-repo): firmwaren ligger nu i
  `/Users/marius/Desktop/Apps/Backend/SOVS/SOVS-firmware` (GitHub
  `Marius-Bjerregaard/SOVS`), bygges af GitHub Actions og flashes med
  macOS-appen. Build-siden på `dockge` og Gitea bruges ikke længere.

## Færdig, når

1. Appen bygger, og eksisterende tests er grønne.
2. Ingen kode læser eller skriver noget fra punkt 8 eller 11.
3. Timer-siden viser bilens 3 timere og kan sætte, tænde, slukke og nulstille dem.
4. Ladestrøm tilbyder 5, 10, 13 og 16 A, og 16 A vises som valgt, når `v/c/climit` er 32.
5. Temperatur og forrude sættes med `xvg charge profile set 0 ...`.
6. Notifikationer med de nye undertyper vises med rigtig titel.
7. "Flash modul" kan hente en release fra det private repo med token.

## Push-serveren (ikke app-agenternes opgave, men hører til)

`PushAPNSv2.pm` på `ovmsv2` skal tjekkes for de gamle undertyper
(`Climate control`, `Charging`, `Charge control`, `Lock`) og de fjernede metrics
(`xvg.c.socstop`, `xvg.cc.timer*`). Events `xvg.climate.on/off` og metrics
`v.e.hvac`, `v.c.charging`, `xvg.cc.end` er uændrede.
