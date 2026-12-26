#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
case "$(uname -m)" in
    arm64|aarch64) ;;
    *) echo 'SKIP: static native references require an AArch64 host' >&2; exit 77 ;;
esac
mode=${1:-all}
case "$mode" in all|memory|fp|atomic|publication) ;; *) echo 'usage: run.sh [all|memory|fp|atomic|publication] [--ubsan|--asan]' >&2; exit 2 ;; esac
sanitizer=
case "${2:-}" in
    '') ;;
    --ubsan) sanitizer='-O1 -g -fsanitize=undefined -fno-sanitize-recover=all' ;;
    --asan) sanitizer='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all' ;;
    *) exit 2 ;;
esac
test "$#" -le 2 || exit 2
work=$(mktemp -d "${TMPDIR:-/tmp}/arm64viz-native-validation.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
fingerprint=$(shasum -a 256 "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizNative.c" \
    "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizBlockCache.c" "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizGuestMemory.c" "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizSparseRAM.c")
"${CC:-clang}" -std=c11 -O2 $sanitizer -pthread \
    -I "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/include" -I "$root/Dependencies/Pinecone64/Sources/ARM64VizNative" \
    "$root/scripts/native-runtime-validation/regression.c" \
    "$root/scripts/native-runtime-validation/sequences.S" \
    "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizBlockCache.c" \
    "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizGuestMemory.c" "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizSparseRAM.c" -lm -o "$work/regression"
after=$(shasum -a 256 "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizNative.c" \
    "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizBlockCache.c" "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizGuestMemory.c" "$root/Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizSparseRAM.c")
test "$fingerprint" = "$after" || { echo 'RETRY: production sources changed during compilation' >&2; exit 3; }
printf '%s\n' "$fingerprint"
"$work/regression" "$mode"
