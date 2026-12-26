#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
native="$root/Dependencies/Pinecone64/Sources/ARM64VizNative"
work=$(mktemp -d "${TMPDIR:-/tmp}/arm64viz-operations.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
case "${1:-}" in
    "") set -- -O3 ;;
    --ubsan) set -- -O1 -g -fsanitize=undefined -fno-sanitize-recover=all ;;
    *) echo "usage: $0 [--ubsan]" >&2; exit 2 ;;
esac
"${CC:-clang}" -std=c11 "$@" -I"$native/include" -I"$native" \
    "$root/scripts/native-trace-operations.c" "$native/ARM64VizBlockCache.c" \
    "$native/ARM64VizGuestMemory.c" "$native/ARM64VizSparseRAM.c" -lm -o "$work/check"
"$work/check"
