#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Compile the real Darwin kqueues and cooperative poll with only the kernel
# services around them stubbed out. The input tree is never modified.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
linux=$(cd "$1" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
src=arch/um/os-Darwin
mkdir -p "$work/$src/skas"
for file in irq.c irq.h smp.c time.c internal.h skas/process.c; do
    cp "$linux/$src/$file" "$work/$src/$file"
done
cd "$work"
# Accept a clean checkout at either end of the overlay.
if ! grep -q '^int darwin_irq_pending(' "$src/irq.c"; then
    git apply --check "$here"/series/*.patch
    git apply "$here"/series/*.patch
fi
cd "$src"
sed -e '/^#include <irq_user.h>/d' -e '/^#include <os.h>/d' -e '/^#include "internal.h"/d' irq.c > irq.inc
awk '/^void darwin_irq_kick_guest\(/ || /^unsigned int darwin_ipi_guest_snapshot\(/ {p=1} p; /^}/ {p=0}' smp.c > smp.inc
awk '/^struct darwin_idle_wait \{/ || /^struct darwin_cpu_timer \{/ ||
     /^static struct darwin_cpu_timer / || /^static int consume_expired_timer\(/ ||
     /^void darwin_timer_poll\(/ {p=1} p; /^}/ || /^static struct darwin_cpu_timer cpu_timers/ {p=0}' time.c > timer.inc
cc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -O2 \
   -fsanitize=address,undefined -fno-sanitize-recover=all -I. "$here/irq-test.c" -o "$work/test"
"$work/test"
