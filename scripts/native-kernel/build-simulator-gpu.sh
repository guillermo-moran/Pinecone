#!/bin/sh
# Build the pinned Simulator software-rendering dependency prefix.
set -eu
if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    echo "usage: $0 UPSTREAM_CHECKOUT [--xcode-26-compat]" >&2
    exit 2
fi
source_dir=$(cd "$1" && pwd)
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
python3 "$script_dir/artifacts.py" source "$source_dir" >/dev/null
if [ "$#" -eq 2 ]; then
    [ "$2" = --xcode-26-compat ] || { echo "unknown option: $2" >&2; exit 2; }
    if git -C "$source_dir" apply --check "$script_dir/xcode-26-gpu.patch" 2>/dev/null; then
        git -C "$source_dir" apply "$script_dir/xcode-26-gpu.patch"
    else
        git -C "$source_dir" apply --reverse --check "$script_dir/xcode-26-gpu.patch"
    fi
fi
patch_file="$script_dir/simulator-gpu-debug.patch"
if git -C "$source_dir" apply --check "$patch_file" 2>/dev/null; then
    git -C "$source_dir" apply "$patch_file"
else
    git -C "$source_dir" apply --reverse --check "$patch_file"
fi
"$source_dir/dependencies/prepare.sh" --product apple-gpu-vulkan-experiment
"$source_dir/dependencies/prepare.sh" \
    --archive-manifest "$source_dir/dependencies/llvm/archives.tsv"
"$source_dir/dependencies/build-apple-gpu.sh" --platform ios-simulator \
    --jobs "${PINECONE_BUILD_JOBS:-6}"
