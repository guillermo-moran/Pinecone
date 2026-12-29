#!/bin/sh
set -eu

# One Alpine image for both SDKs. Only the host frameworks are platform-specific.
# Explicit staging paths remain a pair for custom builds.
if test -z "${PINECONE_NATIVE_KERNEL_ASSETS:-}" && test -z "${PINECONE_NATIVE_KERNEL_FRAMEWORKS:-}"; then
    test -n "${TARGET_BUILD_DIR:-}" || exit 0
    case "${PLATFORM_NAME:-}" in
        iphoneos) slice=device ;;
        iphonesimulator) slice=simulator ;;
        *) echo "error: Unsupported Pinecone platform: ${PLATFORM_NAME:-unset}" >&2; exit 1 ;;
    esac
    root=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
    staging="$root/.build/alpine-native"
    export PINECONE_NATIVE_KERNEL_ASSETS="$staging/NativeKernel"
    export PINECONE_NATIVE_KERNEL_FRAMEWORKS="$staging/$slice/frameworks"
    if ! test -f "$PINECONE_NATIVE_KERNEL_ASSETS/alpine/manifest.json" || ! test -d "$PINECONE_NATIVE_KERNEL_FRAMEWORKS"; then
        echo "error: Stage Alpine in $PINECONE_NATIVE_KERNEL_ASSETS and $PLATFORM_NAME frameworks in $PINECONE_NATIVE_KERNEL_FRAMEWORKS. See Apps/iOS/MobileOSHost/README.md." >&2
        exit 1
    fi
    python3 "$root/scripts/native-kernel/artifacts.py" verify-ios-stage "$staging" "$slice"
fi
exec python3 "$(dirname "$0")/embed-native-kernel.py"
