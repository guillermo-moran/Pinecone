#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"${CC:-clang}" -std=c11 -O2 -I"$root/Dependencies/Pinecone64/Sources/ARM64VizNative" \
    "$root/scripts/ace/planner.c" -o "$work/planner"
"$work/planner" "$work/plan.cache"
