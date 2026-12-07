#!/usr/bin/env bash
# Clean rebuild: removes the build directory, then builds in Docker.
# (A clean build also regenerates the web UI asset bundles.)
set -euo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
rm -rf "$REPO/ovms/vehicle/OVMS.V3/build"
exec "$REPO/build-docker.sh"
