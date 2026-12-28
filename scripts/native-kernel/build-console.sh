#!/bin/sh
# Build the pinned CPU-only UML library for the native kernel console probe.
set -eu
if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
    echo "usage: $0 UPSTREAM_CHECKOUT BUILD_DIRECTORY [--xcode-26-compat]" >&2
    exit 2
fi
source_dir=$(cd "$1" && pwd)
build_dir=$2
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
python3 "$script_dir/artifacts.py" source "$source_dir" >/dev/null
patches="native-interpreter-only native-interpreter-api-stubs native-c-engine native-guard-views native-execution-revocation adaptive-dispatch"
project_dir=$(CDPATH= cd -- "$script_dir/../.." && pwd)
[ -f "$script_dir/c-engine-generation-policy.hpp" ] || { echo "missing native C generation policy header" >&2; exit 2; }
if [ "$#" -eq 3 ]; then
    [ "$3" = --xcode-26-compat ] || { echo "unknown option: $3" >&2; exit 2; }
    patches="$patches xcode-26-console"
fi
for name in $patches; do
    patch_file="$script_dir/$name.patch"
    if git -C "$source_dir" apply --check "$patch_file" 2>/dev/null; then
        git -C "$source_dir" apply "$patch_file"
    elif ! git -C "$source_dir" apply --reverse --check "$patch_file" 2>/dev/null; then
        echo "Incompatible changes in $source_dir for $(basename "$patch_file"). Use a fresh pinned Kernarium checkout." >&2
        exit 1
    fi
done
cmake -S "$source_dir" -B "$build_dir" -G Ninja \
    -DCMAKE_PROJECT_TOP_LEVEL_INCLUDES="$script_dir/c-dispatch-codegen.cmake" \
    -DCMAKE_TOOLCHAIN_FILE="$source_dir/cmake/toolchains/Apple.cmake" \
    -DCMAKE_BUILD_TYPE=Release \
    -DPINECONE_SOURCE_DIR="$project_dir" \
    -DUML_BUILD_CLI=OFF \
    -DUML_BUILD_KERNEL_RUNNER=ON -DUML_BUILD_GPU=OFF \
    -DUML_BUILD_AUDIO=OFF -DUML_BUILD_NETWORK_PROVIDER=OFF \
    -DUML_BUILD_UNIT_TESTS=OFF -DUML_BUILD_INTEGRATION_TESTS=OFF \
    -DUML_BUILD_TOOLING_TESTS=OFF
cmake --build "$build_dir" --target uml_emulator --parallel

python3 "$script_dir/record-cpu-build.py" "$build_dir/darwin/emulator/libuml_emulator.a"
