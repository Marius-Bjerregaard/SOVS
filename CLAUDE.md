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
  default 1). The MCP2515 driver is switched off in `config/sdkconfig`, so no
  other `can3` exists. Plain `VWEG` on this board sees nothing from the car.
- Config instead of code: `config/sdkconfig`, `config/partitions4M.csv`,
  `config/config.txt`.
- Charge current: do not add or write values other than upstream's 5/10/13/32 A
  until 16 A has been verified on the car (`xvg charge profile list` showing
  MaxA 16 after picking 16 A in the infotainment). A raw value above 32 can
  break charging until a dealer visit.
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
