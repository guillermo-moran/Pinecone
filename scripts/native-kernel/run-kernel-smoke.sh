#!/bin/sh
set -eu
if [ "$#" -lt 3 ]; then
    echo "usage: run-kernel-smoke.sh <upstream-source> <upstream-build> <vmlinux> [kernel arguments...]" >&2
    exit 2
fi
source_root=$1
build_root=$2
kernel_image=$3
shift 3
script_root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
smoke_dir=$(mktemp -d "${TMPDIR:-/tmp}/pinecone-kernel-smoke.XXXXXX")
trap 'rm -rf "$smoke_dir"' EXIT HUP INT TERM
deployment=$(sed -n 's/^CMAKE_OSX_DEPLOYMENT_TARGET:STRING=//p' "$build_root/CMakeCache.txt")
if [ -z "$deployment" ]; then
    echo "Cannot determine the native library deployment target." >&2
    exit 2
fi
xcrun clang -mmacosx-version-min="$deployment" -std=c11 -I "$source_root/darwin/api/include" \
    -c "$script_root/kernel-smoke.c" -o "$smoke_dir/main.o"
xcrun clang++ -mmacosx-version-min="$deployment" "$smoke_dir/main.o" \
    -Wl,-force_load,"$build_root/darwin/emulator/libuml_emulator.a" \
    -Wl,-export_dynamic -framework Foundation -lcompression -o "$smoke_dir/kernel-smoke"
# The kernel changes signal handling, so enforce the deadline from its parent.
# A kernel without a root filesystem is expected to stop at root mounting.
python3 - "$smoke_dir/kernel-smoke" "$kernel_image" "$@" 3<&0 <<'PY'
import os
import subprocess
import sys

deadline = int(os.environ.get("PINECONE_KERNEL_SMOKE_SECONDS", "60"))
if not 1 <= deadline <= 3600:
    raise ValueError("PINECONE_KERNEL_SMOKE_SECONDS must be 1–3600")
try:
    result = subprocess.run(sys.argv[1:], stdin=3, timeout=deadline)
except subprocess.TimeoutExpired:
    print(f'Native kernel smoke reached the {deadline} second host deadline.', file=sys.stderr)
    sys.exit(124)
sys.exit(result.returncode if result.returncode >= 0 else 128 - result.returncode)
PY
