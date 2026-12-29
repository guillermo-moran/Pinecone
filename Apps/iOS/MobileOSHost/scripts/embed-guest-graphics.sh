#!/bin/sh
set -eu

# The bundled Alpine kernel translates Pinecone's 2D batch resource IDs only
# when virtio-gpu does not advertise VirGL. ARM64Viz discovers renderers in
# the app bundle, so staging libraries for another app must not select our ABI.
case "${PINECONE_GUEST_VIRGL:-NO}" in
    YES)
        if ! test -d "$SRCROOT/../../../.build/graphics/runtime/${PLATFORM_NAME:?}"; then
            echo "error: Pinecone requires staged VirGL frameworks for $PLATFORM_NAME" >&2
            exit 1
        fi
        exec sh "$SRCROOT/../../../scripts/graphics/embed-renderer-frameworks.sh"
        ;;
    NO) ;;
    *) echo "error: PINECONE_GUEST_VIRGL must be YES or NO" >&2; exit 1 ;;
esac

# Xcode can reuse the previous .app during incremental builds. Remove only
# the optional renderer's files, never native Mesa or the shared staging area.
case "${WRAPPER_NAME:?}" in
    */*|.app) exit 1 ;;
    *.app) ;;
    *) exit 1 ;;
esac
app="${TARGET_BUILD_DIR:?}/$WRAPPER_NAME"
test ! -L "$app" && test ! -L "$app/Frameworks" && test ! -L "$app/GraphicsNotices" || exit 1
for name in GLESv2 EGL epoxy.0 virglrenderer.1; do
    rm -rf "$app/Frameworks/$name.framework"
done
for notice in REVISIONS ANGLE.txt libepoxy.txt virglrenderer.txt; do
    rm -f "$app/GraphicsNotices/$notice"
done
