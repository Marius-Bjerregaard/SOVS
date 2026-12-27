#!/usr/bin/env bash
# Host unit tests (plain g++, a few seconds): upstream's e-Golf tests, then the
# SOVS layer's own tests once that component exists, and the build server's.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
make -C "$ROOT/ovms/vehicle/OVMS.V3/components/vehicle_vwegolf/tests" clean test
if [ -f "$ROOT/components/vehicle_vwegolf_sovs/tests/Makefile" ]; then
  make -C "$ROOT/components/vehicle_vwegolf_sovs/tests" clean test
fi
python3 -B "$ROOT/tools/buildflash/test_server.py"
