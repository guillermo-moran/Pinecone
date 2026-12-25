#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Make a separate producer and a pinned Linux checkout for the Apple UML build.
# Existing source trees and accepted artifacts stay untouched.
set -euo pipefail
if [[ $# != 3 ]]; then
    echo "usage: $0 KERNARIUM REPLAYED_LINUX NEW_OUTPUT_DIRECTORY" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd -P)
upstream=$(cd "$1" && pwd -P)
base=$(cd "$2" && pwd -P)
before=771c99352b2a5383647e32f7823c7575c451b94a
after=02ea73773a531e213046436719d5a7f8fab4a0e3
line=kernel/mainline-6.18
test "$(git -C "$base" rev-parse 'HEAD^{tree}')" = "$before"
grep -Fxq "UML_KERNEL_FINAL_TREE='$before'" "$upstream/$line/patches/metadata.env"
mkdir "$3"
out=$(cd "$3" && pwd -P)
producer="$out/producer"
source_dir="$out/linux"
case "$out/" in
    "$base/"*|"$upstream/kernel/"*|"$upstream/scripts/"*|"$upstream/darwin/"*)
        echo "Place the output outside the copied trees" >&2; exit 1 ;;
esac
mkdir "$producer"
for dir in kernel scripts darwin; do cp -R "$upstream/$dir" "$producer/"; done
git clone --local --no-checkout --quiet "$base" "$source_dir"
# Preserve a sparse Linux replay's exclusions, including case-colliding UAPI names.
sparse=$(git -C "$base" rev-parse --path-format=absolute --git-path info/sparse-checkout)
if [[ "$(git -C "$base" config --bool core.sparseCheckout || :)" = true ]]; then
    cp "$sparse" "$source_dir/.git/info/sparse-checkout"
    git -C "$source_dir" config core.sparseCheckout true
    git -C "$source_dir" config core.sparseCheckoutCone "$(git -C "$base" config --bool core.sparseCheckoutCone || echo false)"
fi
git -C "$source_dir" checkout --quiet --detach "$(git -C "$base" rev-parse HEAD)"
git -C "$source_dir" -c commit.gpgSign=false -c user.name='OpenAI Codex' -c user.email=codex@openai.com \
    am --committer-date-is-author-date "$here"/series/*.patch
test "$(git -C "$source_dir" rev-parse 'HEAD^{tree}')" = "$after"
test -z "$(git -C "$source_dir" status --porcelain --untracked-files=all)"
cd "$producer"
cp -R "$here/series" "$line/patches/pinecone"
meta="$line/patches/metadata.env"
sed -e "/^UML_KERNEL_SERIES=/s|'$| $line/patches/pinecone:pinecone/irq'|" \
    -e "/^UML_KERNEL_OWNED_SERIES=/s|'$| $line/patches/pinecone'|" \
    -e "/^UML_KERNEL_FINAL_TREE=/s/$before/$after/" "$meta" > "$meta.new"
mv "$meta.new" "$meta"
test "$(python3 -B kernel/common/tooling/kernel_series.py tree --metadata "$meta" --source "$source_dir")" = "$after"
printf 'UML_KERNEL_SOURCE_DIR=%s\n' "$source_dir" > "$line/source-location.conf"
printf 'Verified Linux tree %s\nProducer %s\n' "$after" "$producer"
