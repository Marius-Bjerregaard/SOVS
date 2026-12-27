# SOVS-firmware — repo notes (GitHub: Marius-Bjerregaard/SOVS, private)

Module firmware for a 2016 VW e-Golf (LilyGo T-Call, 4 MB). See README.md.

## Rules

- **Never edit anything under `ovms/`.** It is the official OVMS repo as a git
  submodule and must stay unmodified. If official OVMS has a bug, the fix is a
  PR upstream; SOVS features go in `components/` as separate files.
- **Upstream wins** where both do the same thing (CAN decoding, BAP channel,
  wake, climate/charge start/stop, the car's profiles and timers). The SOVS
  layer only adds what upstream has nothing for.
- The SOVS layer is the vehicle type `VWEGS`, a class inheriting from upstream's
  `OvmsVehicleVWeGolf`, in `components/vehicle_vwegolf_sovs/`. Every feature
  group has host tests (`./test.sh`).
- **This board needs `VWEGS`, not `VWEG`.** Official `VWEG` talks to the comfort
  bus as `can3` (second MCP2515), which the T-Call does not have: the comfort bus
  is on `can1`. `SovsKcanAlias` (sovs_extras.cpp) makes the name `can3` resolve
  to `can1` before the official class is constructed (config `xvg kcan_bus`,
  default 1). Plain `VWEG` on this board sees nothing from the car.
- **FCAN is `can2`** (the T-Call's MCP2515, listen-only, config `xvg fcan`,
  default yes). Upstream registers and filters it itself since 2026-12 and reads
  `0x191` (pack current/voltage) from it when the comfort bus lacks it (this
  car), plus the charge and battery frames while the comfort bus sleeps. The
  layer only adds its extras on top (`ChargeFrame`) and estimates `v.c.current`
  at the wall from the power (`xvg ac_voltage` 230, `xvg ac_eff` 92 %). The
  MCP2515 driver is on in `config/sdkconfig`; its second, pin-less `can3` probes
  absent and the alias replaces the name anyway. PSRAM's extra SPI host is HSPI
  so the MCP2515 keeps VSPI.
- **`xvg obd.enable` must stay off.** Upstream's OBD diagnostics use `can1`, the
  comfort bus on this board; the layer switches the setting off again.
- SOH (`v.b.soh`): only from the full energy in `0x5CA` bits 32-42 (kWh), never
  from energy / SOC (that follows the charge level). It moves with the
  temperature, so it is smoothed over weeks and logged with the temperature
  (`XVG-LOG-SOH`). This car (24 kWh, J840 5QE915227M) does not send `0x5A2`.
  `v.b.temp` is the coldest sensor, `xvg.b.temp.avg` the average.
- Capacity in Ah may be readable by UDS (`0x7E5`, DID `0x74CB`), untested on this
  car, and only on the OBD CAN, which this board has no bus for. Cell voltages
  (DID `0x1E40`-`0x1E97`) are raw / 4096 V on this car, not mV above 1 V as in
  official OVMS, so upstream's cell reading does not fit it.
- "Cable in" (`v.d.cp`) is upstream's, from the plug status in `0x594` d[6] bits
  4-5 (checked against a charge captured on this car, 2026-12-27). Raw in `xvg.c.plug`.
- **One command at a time.** Upstream refuses a second climate/charge/current
  command, with an alert, until the first has released its wake. The layer waits
  (`SOVS_CMD_SETTLE_S`, `CmdBusy()`), and holds an OFF back when it replaces an
  ON that is still starting.
- **App size:** `ovms3.bin` must fit the 0x2f0000 bytes of `factory`, or an
  app-only flash overwrites `/store` (all config). `make.sh` checks. Parts of
  OVMS this module cannot use are off in `config/sdkconfig` for that reason
  (TPMS, CANopen, OBD PID scan / tester present, unused TLS curves). `OBD2ECU`
  stays: upstream's simcom component does not compile without it.
- Config instead of code: `config/sdkconfig`, `config/partitions4M.csv`,
  `config/config.txt`.
- Charge current: the options are 5, 10, 13 and 16 A, 16 A being the maximum
  (Marius, 2026-12-07). The car's menu has 5/10/13 and "Max", which is
  written as 32; with "Max" the on-board charger gives its own limit, 16 A on
  this car. The layer sends a request above 13 A as upstream's 32 and reports
  it back as 16. Never write a raw value other than 5/10/13/32: a value
  above 32 can break charging until a dealer visit. Upstream takes any 2-32 A
  since 2026-12, so the layer picks the step itself.
- OTA: the OTA component is compiled in only because official master does not
  compile without it. The partition table has no OTA slots; never run
  `ota partitions ...` or OTA flashing on this module.

## The rest of the system

- iOS/macOS app: `/Users/marius/Desktop/Apps/Apps/SOVS` (MQTT primary, OVMS v2
  TCP fallback). MQTT topics: `MQTT_TOPICS.md` there.
- Push/MQTT server: LXC `ovmsv2` (OVMS v3 server + `PushAPNSv2.pm`).
- Build/flash server: Docker image `ovms-buildflash` in LXC `dockge`
  (`tools/buildflash/`).
- Legacy firmware: `../OVMS3` (GitHub `SOVS-legacy`, archived; Gitea `OVMS3-sovs`), tag
  `sovs-legacy-2026-12`. Reference only.

## Local test build on the Mac (no Docker)

`.local/` (git-ignored) may hold OVMS's ESP-IDF, the macOS toolchain and a
venv; then:

```sh
export IDF_PATH=$PWD/.local/esp-idf PATH=$PWD/.local/venv/bin:$PWD/.local/bin:$PWD/.local/xtensa-esp32-elf/bin:$PATH
./make.sh -j10
```

Binaries for the car should come from the Docker image / CI, not this build.
