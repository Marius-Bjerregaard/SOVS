# SOVS-firmware

Firmware for the OVMS module (LilyGo T-Call, 4 MB) in a 2016 VW e-Golf.

The module runs the **official OVMS firmware, unmodified**. It is the git
submodule `ovms/` ([openvehicles/Open-Vehicle-Monitoring-System-3](https://github.com/openvehicles/Open-Vehicle-Monitoring-System-3)).
Nothing inside `ovms/` is ever edited. Everything SOVS-specific sits beside it:

| Path | What |
|---|---|
| `ovms/` | Official OVMS, pinned commit. Updated by moving the submodule forward |
| `config/sdkconfig` | Build config: upstream's `support/sdkconfig.lilygo_tc` with GPIO map `lilygo_tc_v10.h`, only e-Golf, no OTA |
| `config/partitions4M.csv` | The module's partition table (factory only, same as the legacy firmware) |
| `config/config.txt` | `config set` commands that replace the legacy fork's code changes |
| `components/` | SOVS's own components, added with `EXTRA_COMPONENT_DIRS` (the `VWEGS` vehicle layer) |
| `helper/` | ESP32-S3 helper that flashes the module over its serial bootloader (Wi-Fi / OVMS link), see `helper/README.md` |
| `tools/buildflash/` | Docker build + browser flash UI, with OVMS's own ESP-IDF |
| `make.sh`, `test.sh` | Build / host tests (inside the image) |
| `build-docker.sh`, `flash-ovms.sh` | Build in Docker / flash with esptool |
| `docs/legacy/` | Notes from the legacy fork (reverse-engineering, hardware, safety) |

The legacy firmware (a fork with source changes all over OVMS) is the repo
`SOVS`, tag `sovs-legacy-2026-12`.

## Build

```sh
git clone --recursive <this repo> && cd SOVS-firmware
./build-docker.sh
```

The build runs OVMS's normal `make` in `ovms/vehicle/OVMS.V3` with
`SDKCONFIG=config/sdkconfig`; output is `ovms/vehicle/OVMS.V3/build/ovms3.bin`
(the directory is git-ignored by upstream, so the submodule stays clean and the
firmware reports upstream's own version, e.g. `3.3.006-568-g0d4f8b941`).

It must be built with **OVMS's ESP-IDF fork** (`openvehicles/esp-idf`), which
the Docker image installs. Stock Espressif IDF 3.3 lacks OVMS's patches.

## Flash

Offsets: bootloader `0x1000`, partition table `0x8000`, app `0x10000`.
Normal update = app only at `0x10000` (keeps all config). See
`tools/buildflash/README.md` and `flash-ovms.sh`.

## Update OVMS

```sh
git -C ovms fetch origin && git -C ovms checkout origin/master
git -C ovms submodule update --init --recursive
./build-docker.sh          # tests + defconfig + build
git add ovms config/sdkconfig && git commit -m "ovms: update to $(git -C ovms describe --tags)"
```

`defconfig` adds new Kconfig symbols with their defaults. New vehicles default
to ON upstream: switch them off in `config/sdkconfig` (only e-Golf fits 4 MB).
The build fails when `ovms3.bin` is larger than the app partition.
