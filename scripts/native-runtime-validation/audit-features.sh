#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/arm64viz-feature-audit.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
# This is a three-file standalone probe, not a package/app/guest build.
swiftc -module-cache-path "$work/module-cache" \
    "$root/Dependencies/Canopy/Dependencies/Pinecone64/Sources/ARM64Interpreter/CPUState.swift" \
    "$root/Dependencies/Canopy/Sources/Canopy/SystemRegisters.swift" \
    "$root/scripts/native-runtime-validation/feature-audit.swift" -o "$work/audit"
"$work/audit"
