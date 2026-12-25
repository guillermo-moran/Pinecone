#!/bin/sh
set -eu
# Staging paths must identify a matched Alpine disk and platform runtime.
if test -z "${PINECONE_NATIVE_KERNEL_ASSETS:-}" && test -z "${PINECONE_NATIVE_KERNEL_FRAMEWORKS:-}"; then
    test -n "${TARGET_BUILD_DIR:-}" || exit 0
    if test "${PLATFORM_NAME:-}" = iphonesimulator; then
        staging=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)/.build/alpine-native/simulator
        if test -f "$staging/NativeKernel/alpine/manifest.json"; then
            export PINECONE_NATIVE_KERNEL_ASSETS="$staging/NativeKernel"
            export PINECONE_NATIVE_KERNEL_FRAMEWORKS="$staging/frameworks"
        fi
    fi
fi
python3 "$(dirname "$0")/embed-native-kernel.py"
