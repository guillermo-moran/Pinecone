#!/bin/sh
# Exercise the actual Pinecone build phase without touching Xcode's products.
set -eu
export SRCROOT="$(cd "$(dirname "$0")/.." && pwd)"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export TARGET_BUILD_DIR="$tmp/Build Products" WRAPPER_NAME=Pinecone.app
export FRAMEWORKS_FOLDER_PATH="$WRAPPER_NAME/Frameworks" UNLOCALIZED_RESOURCES_FOLDER_PATH="$WRAPPER_NAME"
export PLATFORM_NAME=iphoneos CODE_SIGNING_ALLOWED=NO
unset PINECONE_GUEST_VIRGL
phase="$SRCROOT/scripts/embed-guest-graphics.sh"
frameworks="$TARGET_BUILD_DIR/$FRAMEWORKS_FOLDER_PATH"
notices="$TARGET_BUILD_DIR/$WRAPPER_NAME/GraphicsNotices"
renderers="GLESv2 EGL epoxy.0 virglrenderer.1"
native="MesaEGL MesaGallium KRuntime_6_18_4K"
for name in $native; do
    mkdir -p "$frameworks/$name.framework"
    touch "$frameworks/$name.framework/$name"
done
sh "$phase"
for name in $renderers; do test ! -e "$frameworks/$name.framework"; done

if test -d "$SRCROOT/../../../.build/graphics/runtime/$PLATFORM_NAME"; then
    PINECONE_GUEST_VIRGL=YES sh "$phase"
    for name in $renderers; do test -s "$frameworks/$name.framework/$name"; done
    test -f "$notices/REVISIONS"
else
    # Simulate an earlier VirGL build even on a fresh checkout.
    for name in $renderers; do mkdir -p "$frameworks/$name.framework"; done
    mkdir -p "$notices"
    touch "$notices/REVISIONS"
fi

sh "$phase"
for name in $renderers; do test ! -e "$frameworks/$name.framework"; done
for name in $native; do test -f "$frameworks/$name.framework/$name"; done
test ! -e "$notices/REVISIONS"
echo "Pinecone graphics packaging passed"
