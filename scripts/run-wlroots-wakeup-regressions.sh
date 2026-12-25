#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
archive="${1:?Usage: run-wlroots-wakeup-regressions.sh phoc-0.57.0.tar.xz}"
work="$(mktemp -d "${TMPDIR:-/tmp}/wlroots-wakeup.XXXXXX")"
trap 'rm -rf "$work"' EXIT
prefix=phoc-0.57.0/subprojects/wlroots-0.20.x
tar -xf "$archive" -C "$work" "$prefix"
wlr="$work/$prefix"
for name in 0.20.2 dmabuf ownership shm-snapshot wakeup; do
    patch_file="wlroots-pinecone-$name.patch"
    cmp "$root/scripts/patches/$patch_file" "$root/scripts/alpine/phoc/$patch_file.embed"
    patch --fuzz=0 -s -d "$wlr" -p1 < "$root/scripts/patches/$patch_file"
done
{
    sed -n '/^void wlr_seat_touch_send_frame(/,/^int wlr_seat_touch_num_points(/p' \
        "$wlr/types/seat/wlr_seat_touch.c" | sed '$d'
    sed -n '/^static void callback_handle_resource_destroy(/,/^}/p' "$wlr/types/wlr_compositor.c"
    sed -n '/^void wlr_surface_send_frame_done(/,/^}/p' "$wlr/types/wlr_compositor.c"
} > "$work/wakeup-under-test.inc"
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter \
    -DWLR_USE_UNSTABLE -DWLR_PRIVATE= -I"$work" -I"$wlr/include" \
    "$root/scripts/wlroots-wakeup-regression.c" -o "$work/test" \
    $(pkg-config --cflags --libs wayland-server pixman-1)
"$work/test"
