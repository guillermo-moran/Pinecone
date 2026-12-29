#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Build and package the pinned Linux native kernel runtime for iOS Simulator or device.
set -eu
usage()
{
    echo "usage: $0 UPSTREAM_CHECKOUT MAINLINE_KERNEL_ARTIFACT [--device] [--output DIRECTORY] [--xcode-26-compat] [--skip-dependencies] [--configure-only] [--preflight]" >&2
}
[ "$#" -ge 2 ] || { usage; exit 2; }
source_dir=$(cd "$1" && pwd)
kernel_dir=$(cd "$2" && pwd)
shift 2
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
compat=0
skip_dependencies=0
configure_only=0
preflight=0
[ -f "$script_dir/c-engine-generation-policy.hpp" ] || { echo "missing native C generation policy header" >&2; exit 2; }
pinecone_source_dir=$(CDPATH= cd -- "$script_dir/../.." && pwd)
platform=simulator
output_dir=
jobs=${PINECONE_BUILD_JOBS:-6}
while [ "$#" -gt 0 ]; do
    case "$1" in
    --device) platform=device; shift ;;
    --output)
        [ "$#" -ge 2 ] || { usage; exit 2; }
        output_dir=$2
        shift 2
        ;;
    --xcode-26-compat) compat=1; shift ;;
    --skip-dependencies) skip_dependencies=1; shift ;;
    --configure-only) configure_only=1; skip_dependencies=1; shift ;;
    --preflight) preflight=1; skip_dependencies=1; shift ;;
    *) usage; exit 2 ;;
    esac
done
output_dir=${output_dir:-"$source_dir/.build/pinecone-native-$platform-c"}
case "$jobs" in
''|*[!0-9]*) echo "PINECONE_BUILD_JOBS must be a positive integer" >&2; exit 2 ;;
esac
[ "$jobs" -gt 0 ] || { echo "PINECONE_BUILD_JOBS must be positive" >&2; exit 2; }
# A preflight does not patch, download, configure or build anything.
if [ "$preflight" -eq 1 ]; then
    exec python3 "$script_dir/simulator-prerequisites.py" "$source_dir" "$kernel_dir" --platform "$platform"
fi
for tool in python3 git cmake ninja xcrun rsync; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "Required build tool is missing from PATH: $tool" >&2
        exit 1
    }
done
python3 "$script_dir/artifacts.py" source "$source_dir" >/dev/null
patches="native-window-host-pages native-interpreter-only native-interpreter-api-stubs native-c-engine native-guard-views native-execution-revocation adaptive-dispatch"
if [ "$compat" -eq 1 ]; then
    patches="$patches xcode-26-console xcode-26-gpu xcode-26-support xcode-26-simulator xcode-26-audio"
fi
patches="$patches simulator-gpu-debug native-presentation"
for patch in $patches; do
    patch_file="$script_dir/$patch.patch"
    [ -f "$patch_file" ] || { echo "Missing native runtime patch: $patch_file" >&2; exit 1; }
    if git -C "$source_dir" apply --check "$patch_file" 2>/dev/null; then
        git -C "$source_dir" apply "$patch_file"
    elif ! git -C "$source_dir" apply --reverse --check "$patch_file" 2>/dev/null; then
        echo "Incompatible changes in $source_dir for $(basename "$patch_file"). Use a fresh pinned Kernarium checkout." >&2
        exit 1
    fi
done
if [ "$skip_dependencies" -eq 0 ]; then
    dependency_platform=ios-simulator
    if [ "$platform" = device ]; then dependency_platform=ios; fi
    # Upstream preparation verifies the pinned sources and owns network access.
    "$source_dir/dependencies/prepare.sh" --product apple-gpu-vulkan-experiment
    "$source_dir/dependencies/prepare.sh" --archive-manifest "$source_dir/dependencies/llvm/archives.tsv"
    "$source_dir/dependencies/prepare.sh" --product ios-network
    "$source_dir/dependencies/build-apple-gpu.sh" --platform "$dependency_platform" --jobs "$jobs"
    "$source_dir/dependencies/build-ios-network.sh" --platform "$dependency_platform" --jobs "$jobs"
fi
# Use the maintained preset, including required GPU/audio/network providers
# and accepted-kernel validation. Explicit prefixes permit reuse of verified
# private dependencies outside this isolated source checkout.
gpu_prefix=${UML_APPLE_GPU_DEPENDENCY_PREFIX:-"$source_dir/.build/dependencies/apple-gpu-vulkan-experiment/ios-$platform-arm64"}
network_prefix=${UML_IOS_NETWORK_DEPENDENCY_PREFIX:-"$source_dir/.build/dependencies/ios-$platform-arm64/network"}
(
    set --
    if [ -n "${UML_BOOT_BASE_ARCHIVE:-}" ]; then
        archive=$(python3 -c 'from pathlib import Path; import sys; print(Path(sys.argv[1]).resolve(strict=True))' "$UML_BOOT_BASE_ARCHIVE")
        set -- "-DUML_BOOT_BASE_ARCHIVE=$archive"
    fi
    cd "$source_dir"
    cmake --fresh --preset "kernarium-ios-$platform" "$@" \
        -DCMAKE_PROJECT_TOP_LEVEL_INCLUDES="$script_dir/c-dispatch-codegen.cmake" \
        -DUML_MAINLINE_618_KERNEL_ARTIFACT_DIR="$kernel_dir" \
        -DUML_APPLE_GPU_DEPENDENCY_PREFIX="$gpu_prefix" \
        -DUML_IOS_NETWORK_DEPENDENCY_PREFIX="$network_prefix" \
        -DPINECONE_SOURCE_DIR="$pinecone_source_dir"
)
[ "$configure_only" -eq 0 ] || exit 0
(
    cd "$source_dir"
    cmake --build --preset "kernarium-ios-$platform" --target KernariumRuntime --parallel "$jobs"
)
mkdir -p "$output_dir"
output_dir=$(cd "$output_dir" && pwd)
# CMake already emits the runtime as a dynamic framework. Pinecone does not
# consume the upstream app's GPTFDisk/LibZstd or testing XCFramework archives,
# so stage only the frameworks required by this SDK.
python3 "$script_dir/stage-simulator-frameworks.py" \
    --source "$source_dir" --kernel "$kernel_dir" --platform "$platform" \
    --runtime "$source_dir/.build/kernarium-runtime-ios-$platform/Kernarium/Runtime/KRuntime_6_18_4K.framework" \
    --gpu-prefix "$gpu_prefix" --output "$output_dir"
printf '%s\n' "iOS $platform runtime frameworks (Pinecone C CPU) are ready at $output_dir/frameworks"
