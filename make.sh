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
exec make -C "$ROOT/ovms/vehicle/OVMS.V3" "${ARGS[@]}" "$@"
