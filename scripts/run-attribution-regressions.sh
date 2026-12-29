#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ARCHIVE="${1:?Usage: run-attribution-regressions.sh phoc-0.57.0.tar.xz [dedicated-output-dir]}"
WORK="${2:-$(mktemp -d /tmp/pinecone-attribution.XXXXXX)}"
mkdir -p "$WORK/source" "$WORK/swift/Sources/Canopy" "$WORK/swift/Tests/CanopyTests"
cmp "$ROOT/scripts/patches/phoc-pinecone-interactions.patch" "$ROOT/scripts/alpine/phoc/phoc-pinecone-interactions.patch"
tar -xf "$ARCHIVE" -C "$WORK/source" phoc-0.57.0/src phoc-0.57.0/meson.build
SOURCE="$WORK/source/phoc-0.57.0"
for patch_name in phoc-pinecone-layout phoc-pinecone-interactions; do
  patch --batch --fuzz=0 -p1 -d "$SOURCE" -i "$ROOT/scripts/patches/$patch_name.patch" > "$WORK/$patch_name.log"
  if grep -Ei 'offset|fuzz|FAILED|reject' "$WORK/$patch_name.log"; then exit 1; fi
done
EXTRA=()
if [[ "${ATTRIBUTION_SANITIZE:-0}" == 1 ]]; then
  EXTRA=(-fsanitize=address,undefined -fno-omit-frame-pointer)
elif [[ "${ATTRIBUTION_SANITIZE:-0}" == undefined ]]; then
  EXTRA=(-fsanitize=undefined -fno-sanitize-recover=all)
fi
SDK=()
if [[ "$(uname -s)" == Darwin ]]; then SDK=(-isysroot "$(xcrun --sdk macosx --show-sdk-path)"); fi
"${CC:-cc}" -std=gnu11 -g -Wall -Wextra -Werror \
  ${EXTRA[@]+"${EXTRA[@]}"} ${SDK[@]+"${SDK[@]}"} \
  -I"$SOURCE/src" $(pkg-config --cflags glib-2.0) \
  "$ROOT/scripts/phoc-attribution-regression.c" $(pkg-config --libs glib-2.0) \
  -o "$WORK/phoc-attribution-regression"
"$WORK/phoc-attribution-regression" trace-fd-failure | tee "$WORK/c-trace-fd-failure.log"
"$WORK/phoc-attribution-regression" default | tee "$WORK/c-default.log"
# Exercise the real GLib source lifecycle with a fake output and clock.
awk '
  /^phoc_output_(repaint|handle_frame) \(/ { active = 1; count++; print previous }
  active { print }
  /^}/ { active = 0 }
  { previous = $0 }
  END { if (count != 2) exit 1 }
' "$SOURCE/src/output.c" > "$WORK/repaint-under-test.inc"
"${CC:-cc}" -std=gnu11 -g -Wall -Wextra -Werror -Wno-unused-parameter \
  ${EXTRA[@]+"${EXTRA[@]}"} ${SDK[@]+"${SDK[@]}"} \
  -I"$WORK" $(pkg-config --cflags glib-2.0) \
  "$ROOT/scripts/phoc-scheduling-regression.c" $(pkg-config --libs glib-2.0) \
  -o "$WORK/phoc-scheduling-regression"
"$WORK/phoc-scheduling-regression" | tee "$WORK/c-scheduling.log"
awk '
  /^wayland_event_source_(prepare|dispatch) \(/ { active = 1; count++; print previous }
  active { print }
  /^}/ { active = 0 }
  { previous = $0 }
  END { if (count != 2) exit 1 }
' "$SOURCE/src/server.c" > "$WORK/wayland-under-test.inc"
"${CC:-cc}" -std=gnu11 -g -Wall -Wextra -Werror -Wno-unused-parameter \
  ${EXTRA[@]+"${EXTRA[@]}"} ${SDK[@]+"${SDK[@]}"} \
  -I"$WORK" $(pkg-config --cflags glib-2.0) \
  "$ROOT/scripts/phoc-wayland-regression.c" $(pkg-config --libs glib-2.0) \
  -o "$WORK/phoc-wayland-regression"
"$WORK/phoc-wayland-regression" | tee "$WORK/c-wayland.log"
for name in TouchPipeline GuestGraphicsTrace VMPerformanceTimeline ApplicationExecutionPolicy; do
  cp "$ROOT/Dependencies/Canopy/Sources/Canopy/$name.swift" "$WORK/swift/Sources/Canopy/"
done
cp "$ROOT/scripts/attribution-regression-package.swift" "$WORK/swift/Package.swift"
cp "$ROOT/Dependencies/Canopy/Tests/CanopyTests/InputFrameAttributionTests.swift" "$WORK/swift/Tests/CanopyTests/"
CLANG_MODULE_CACHE_PATH="$WORK/module-cache" SWIFTPM_MODULECACHE_OVERRIDE="$WORK/module-cache" \
  swift test --disable-sandbox --package-path "$WORK/swift" --scratch-path "$WORK/swift-build" \
  --cache-path "$WORK/swift-cache" --config-path "$WORK/swift-config" --security-path "$WORK/swift-security" \
  2>&1 | tee "$WORK/swift-tests.log"
printf 'Attribution regression evidence: %s\n' "$WORK"
