#!/usr/bin/env bash
#
# Runs OVMS's own make-based build on the UNMODIFIED upstream tree in ovms/,
# with SOVS's sdkconfig, partition table and (when present) extra components.
# Needs IDF_PATH = OVMS's ESP-IDF fork and the xtensa toolchain on PATH
# (the buildflash Docker image provides both).
#
#   ./make.sh defconfig      refresh config/sdkconfig after an OVMS update
#   ./make.sh -j8            build -> ovms/vehicle/OVMS.V3/build/ovms3.bin
#   ./make.sh menuconfig
#
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ARGS=(SDKCONFIG="$ROOT/config/sdkconfig")
# Only pass the extra component dir when it holds at least one component.
if compgen -G "$ROOT/components/*/component.mk" >/dev/null; then
  ARGS+=(EXTRA_COMPONENT_DIRS="$ROOT/components")
fi
make -C "$ROOT/ovms/vehicle/OVMS.V3" "${ARGS[@]}" "$@"

# The app must fit its partition: /store (all config) starts right after it, and
# neither make nor an app-only flash checks. A too big ovms3.bin is not left behind.
BIN="$ROOT/ovms/vehicle/OVMS.V3/build/ovms3.bin"
if [ -f "$BIN" ]; then
  MAX=$(($(awk -F, '$1 == "factory" { gsub(/ /, "", $5); print $5 }' "$ROOT/config/partitions4M.csv")))
  SIZE=$(($(wc -c < "$BIN")))
  if [ "$MAX" -le 0 ]; then
    echo "ERROR: no factory partition found in config/partitions4M.csv" >&2
    exit 1
  elif [ "$SIZE" -gt "$MAX" ]; then
    mv "$BIN" "$BIN.too-big"
    echo "ERROR: ovms3.bin is $SIZE bytes, $((SIZE - MAX)) more than the app partition ($MAX)." >&2
    echo "Flashing it would overwrite the config in /store. Switch something off in config/sdkconfig." >&2
    exit 1
  fi
  echo "ovms3.bin: $SIZE of $MAX bytes, $((MAX - SIZE)) free"
fi
