#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Compare the native renderer with a separately installed reference Pixman.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/pinecone-raster.XXXXXX")
trap 'rm -rf "$work"' EXIT
pkg-config --exists pixman-1 || { echo "Install Pixman development headers and pkg-config." >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -O2 -Wall -Wextra -Werror \
    "$here/c-engine-raster-differential.cpp" $(pkg-config --cflags --libs pixman-1) \
    -o "$work/raster"
"$work/raster"
