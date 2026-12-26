#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
native="$root/Dependencies/Pinecone64/Sources/ARM64VizNative"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"${CC:-clang}" -std=c11 -O2 -I"$native/include" -I"$native" \
    "$root/scripts/ace/differential.c" "$native/ARM64VizBlockCache.c" \
    "$native/ARM64VizGuestMemory.c" "$native/ARM64VizSparseRAM.c" \
    -lm -o "$work/differential"
"$work/differential"
