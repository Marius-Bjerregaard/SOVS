#!/usr/bin/env bash
#
# Flash the OVMS V3 firmware to a connected module (factory-only 4MB layout).
#
# WHY THIS SCRIPT EXISTS: after a partition-layout change (e.g. removing OTA, see
# config/partitions4M.csv) the module repeatedly ended up in a boot loop
# printing:
#     invalid header: 0xffffffff
#     rst:0x10 (RTCWDT_RTC_RESET),boot:0x13 (SPI_FAST_FLASH_BOOT)
# That means no valid app image at the factory offset 0x10000 — i.e. the flash
# step missed the app or used an old OTA-era offset. Flashing ALL THREE binaries
# at the fixed offsets below fixes it every time. This is NOT an app-code bug.
#
# CONFIRMED (2026-06): the recurring cause was an incremental-flash function in
# the user's flasher that skipped the app at 0x10000. A FULL erase + flash is the
# known-good fix on this setup — prefer `--erase` if a plain flash still loops.
#
# Usage:
#   ./flash-ovms.sh [PORT] [BAUD]            # flash bootloader+parttable+app
#   ./flash-ovms.sh --erase [PORT] [BAUD]    # full chip erase first (wipes NVS!)
#
# Examples:
#   ./flash-ovms.sh /dev/ttyUSB0
#   ./flash-ovms.sh --erase /dev/ttyUSB0 460800
#
# Build the binaries first with ./build-docker.sh (output under
# ovms/vehicle/OVMS.V3/build/). Requires esptool.py on PATH (override via $ESPTOOL).
#
set -euo pipefail

ERASE=0
if [ "${1:-}" = "--erase" ]; then ERASE=1; shift; fi

PORT="${1:-/dev/ttyUSB0}"
BAUD="${2:-460800}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD="$SCRIPT_DIR/ovms/vehicle/OVMS.V3/build"
ESPTOOL="${ESPTOOL:-esptool.py}"

# Fixed flash offsets for this ESP32 board / factory-only 4MB layout.
# Keep in sync with config/partitions4M.csv and CONFIG_PARTITION_TABLE_OFFSET.
BOOTLOADER_OFFSET=0x1000
PARTTABLE_OFFSET=0x8000
APP_OFFSET=0x10000

for f in bootloader/bootloader.bin partitions4M.bin ovms3.bin; do
  if [ ! -f "$BUILD/$f" ]; then
    echo "ERROR: missing $BUILD/$f" >&2
    echo "Build first:  ./build-docker.sh" >&2
    exit 1
  fi
done

if [ "$ERASE" = "1" ]; then
  echo ">> FULL ERASE on $PORT (this also wipes NVS: wifi/server/xvg config) ..."
  "$ESPTOOL" --chip esp32 -p "$PORT" -b "$BAUD" erase_flash
fi

echo ">> Writing bootloader ($BOOTLOADER_OFFSET), partition table ($PARTTABLE_OFFSET), app ($APP_OFFSET) on $PORT ..."
"$ESPTOOL" --chip esp32 -p "$PORT" -b "$BAUD" write_flash \
  "$BOOTLOADER_OFFSET" "$BUILD/bootloader/bootloader.bin" \
  "$PARTTABLE_OFFSET"  "$BUILD/partitions4M.bin" \
  "$APP_OFFSET"        "$BUILD/ovms3.bin"

echo
echo ">> Done. Open the serial monitor at 115200 baud and confirm it boots past"
echo "   'rst:0x...' WITHOUT 'invalid header: 0xffffffff'. If it still loops,"
echo "   re-run with --erase (clears stale OTA data), then re-enter config."
