#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
export CANOPY_GRAPHICS_DIR="${CANOPY_GRAPHICS_DIR:-$root/.build/graphics}"
exec sh "$root/Dependencies/Canopy/scripts/graphics/build-renderer-dependencies.sh" "$@"
