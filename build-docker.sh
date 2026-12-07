#!/usr/bin/env bash
# Build the firmware in the ovms-buildflash Docker image (OVMS's own ESP-IDF).
# Output: ovms/vehicle/OVMS.V3/build/{bootloader/bootloader.bin,partitions4M.bin,ovms3.bin}
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IMAGE="${OVMS_BUILD_IMAGE:-ovms-buildflash}"
git -C "$ROOT" submodule update --init --recursive
docker build -t "$IMAGE" "$ROOT/tools/buildflash"
docker run --rm -t -v "$ROOT":/project -w /project "$IMAGE" \
  bash -lc './test.sh && ./make.sh defconfig && ./make.sh -j"$(nproc)"'
ls -la "$ROOT"/ovms/vehicle/OVMS.V3/build/ovms3.bin
