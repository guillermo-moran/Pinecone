# Native Linux kernel runtime

Pinecone's native kernel path embeds Kernarium's Darwin User-mode Linux runtime.
When Pinecone finds a staged Alpine manifest, the host executes a compiled ARM64
Linux kernel and Pinecone's C interpreter runs Alpine applications. With no
manifest, Pinecone's C interpreter runs both the guest kernel and applications.

The native build links one ARM64 interpreter. The upstream ABI calls its
interpreter slot `gadgets`, and `native-c-engine.patch` routes that slot to
Pinecone. The runtime excludes the upstream ARM64 gadget executor, JIT and
executable-memory engine. The bridge sets `use_jit=0` and checks for a matching
Pinecone engine before accepting a runtime.

The upstream source is pinned in
[`scripts/native-kernel/upstream.json`](../scripts/native-kernel/upstream.json)
to the commit behind release `1.0b15-release`. This release uses runtime API 43
and host/kernel bridge ABI 26. The native runtime requires a kernel bundle
with the matching bridge ABI and fingerprint.

## Source and console library

Python 3, Git, CMake 3.27 or newer, Ninja, an Apple silicon Mac and Xcode command
line tools are required. Acquire the exact source and build the CPU-only library
with the repository helpers. Use a fresh checkout if the source directory
already contains patches from a previous integration.

```sh
python3 scripts/native-kernel/artifacts.py source /path/to/Kernarium
scripts/native-kernel/build-console.sh /path/to/Kernarium /path/to/build
```

Upstream targets Apple platform version 27. The optional
`--xcode-26-compat` argument applies the checked-in compatibility patch to the
separate upstream checkout. It lowers the console library's macOS deployment target
to 26.2.
The patch is limited to the CPU-only console experiment. It does not establish
compatibility of the GPU, camera, audio or iOS framework products with Xcode 26.

The library is produced at `darwin/emulator/libuml_emulator.a` inside the build
directory. Its public headers are in upstream `darwin/api/include/uml`. The
console smoke harness and runner are under `scripts/native-kernel/`.

## iOS Simulator framework build

Use the mainline Linux 6.18 ARM64 4 KiB kernel artifact
(`mainline-6.18-arm64-4k-20261117-6.18.60-vd2`) with the
`kernarium-ios-simulator` preset. Supply the extracted artifact from a
compatible Kernarium build. The bundled full-system Linux `Image` and
initramfs use a different interface. The helper builds the GPU and network
dependencies, then stages the kernel runtime alongside its graphics frameworks.

Kernarium also requires the pinned arm64 Linux boot archive. The default
location in its checkout is
`.build/rootfs/starter-20260928-boot-base-r1/uml-boot-base-aarch64.cpio.gz`.
Set `UML_BOOT_BASE_ARCHIVE` to use a copy elsewhere. The preflight checks
its size and SHA-256 digest against `scripts/native-kernel/upstream.json`.

Pinecone also has a separate local boot base for Alpine, `pinecone-alpine-r1`.
It uses the pinned Kernarium starter init, Alpine's static BusyBox 1.38.0-r13
and static e2fsprogs 1.47.4 utilities for ARM64. The archive and the kernel
are local build products. To use that exact archive in a fresh pinned checkout,
apply `scripts/native-kernel/alpine-boot-base.patch` there and place the archive under
`.build/rootfs/pinecone-alpine-r1/uml-boot-base-aarch64.cpio.gz` in that checkout.
Run the checkout's `tools/rootfs/boot-ramdisk/verify_base.py --architecture aarch64
--archive PATH` before building. The two releases have independent digests.

```sh
scripts/native-kernel/build-simulator.sh /path/to/Kernarium \
  /path/to/mainline-kernel --xcode-26-compat --output /path/to/native-simulator
```

The kernel argument is the extracted bundle directory containing
`kernel-artifact.json` and `kernel/vmlinux`. The output's `frameworks` directory
holds the runtime and its dynamic graphics dependencies for app embedding.
Both builds require Pinecone's C CPU and advertise A64 with CRC32 and SHA256.
The helper records the CPU and policy in `framework-provenance.json`. The
`--xcode-26-compat` option applies the console, GPU, supporting dependency,
camera and audio compatibility patches to the isolated pinned checkout. The graphics
producer builds AArch64 LLVM libraries for Simulator llvmpipe. Build tools must
include CMake, Ninja, Meson, pkg-config, Autoconf/Automake, bison, flex and rsync, plus Python modules
Mako, packaging and PyYAML.
Use `--preflight` for a read-only JSON inventory of the kernel bundle and missing
GPU/network prefix files. This performs no downloads, patches or configuration.
Use `--skip-dependencies --configure-only` for authoritative CMake verification of
existing prefixes without rebuilding them. `UML_APPLE_GPU_DEPENDENCY_PREFIX` and
`UML_IOS_NETWORK_DEPENDENCY_PREFIX` can point to already verified prefixes outside
the upstream checkout. The staged output includes platform checks, privacy
manifests, runtime dSYM when present, and SHA-256 provenance. Staging checks the
current engine and generation-policy marker before replacing the output.

`simulator-gpu-debug.patch` explicitly enables `-g` in the cross-file compiler
arguments while retaining Release `-O3` and disabled assertions. This fixes empty
Mesa dSYMs when Meson reports `debug=true` but omits `-g` from the generated target
commands. The original nonempty-debug-info verifier is kept intact. An optional
local LLVM cache is accepted only after archive, recipe, target and all-file
hashes match its receipt; normal clean builds still produce LLVM from the pinned
source archive.

## Stage Alpine Linux

Use a compatible Alpine root filesystem in EROFS or raw ext4 format. Keep
the `.ext4` suffix so staging can mark the copied base read-only. Provide a
separate, disposable writable overlay seed. The last argument names a new
directory under the asset root.

```sh
python3 scripts/native-kernel/artifacts.py stage --guest alpine \
  --runtime /path/to/native-simulator/frameworks/KRuntime_6_18_4K.framework/KRuntime_6_18_4K \
  --rootfs /path/to/rootfs.ext4 --overlay /path/to/overlay.img \
  /path/to/NativeKernel/alpine
```

The iOS Simulator build discovers the pair automatically when frameworks are
built into `.build/alpine-native/simulator/frameworks` and the stage destination
is `.build/alpine-native/simulator/NativeKernel/alpine` under the project root.
If Simulator installation restores write permission on the bundled ext4 file,
Pinecone makes a private read-only copy at launch. Reinstalling the app refreshes
that copy, including when the disk size stays the same.

On Kernarium, the Alpine init script uses the UML serial console and starts
the graphical session automatically. The native GPU uses standard VirGL.
The full-system GPU accepts Pinecone's DRM Pixman commands. The native VM
keeps these commands off the VirGL stream and accelerates common Pixman
operations in the host CPU instead.

### Resizing the native display

The iOS host picks the initial mode from the usable SwiftUI view, then
updates the Metal drawable on layout changes. At scale 1 the desktop uses
roughly one pixel per point. Compact layouts aim for at least 400 pixels of
width and 560 pixels of height within a 720 × 1280 pixel budget. The width
rounds down to a multiple of eight for DRM CVT timings. Kernarium coalesces
changes before it notifies the running guest. Phoc's `scale-to-fit` setting
lets oversized application windows shrink to the space above the keyboard.
The Duo cover uses the entire display, including the camera-side inset.
The iOS controls share the top bar with Phosh. The GTK 4 theme moves
maximized window buttons inward so they clear the portrait camera even
when Phoc scales the app to half size. Apps with custom title bars may
place their own controls beneath the cutout.

Phoc 0.57.0-r13 includes the embedded wlroots virtual-connector patch.
On a preferred mode change, it requests a mode on the existing output.
It reuses the boot mode when possible and avoids appending a new mode
for every window size. The image's `/etc/phosh/phoc.ini` should contain
`scale = 1` under `[output:Virtual-1]` and omit a forced resolution.

For a manual check, boot the iPhone Duo simulator closed, unlock Alpine,
open Calculator and enter digits. Switch to Open and back to Closed. Check
that the value survives, the keypad responds at its new positions and
Home remains reachable. Repeat with the device rotated. During a pending
resize, input outside the visible desktop is ignored. Run the geometry
and bridge tests with `swift test --filter PineconeNativeKernelTests`.

### Guest scheduling and Wayland wakeups

The native Alpine session starts with two vCPUs. Linux can run Phoc and
Phosh concurrently, including while a Wayland client prepares the next
buffer. The session launcher forks Phoc's log drain before requesting
nice −5 for the desktop. Settings preloading and Squeekboard request normal
priority in their own children before startup. Failure to change priority
leaves both helpers available.

Phoc 0.57.0-r11 embeds a wlroots patch that flushes a client's completed
touch frame or cancellation before idle rendering can delay delivery.
It also flushes a surface's frame callbacks together when one or more
were pending. The regular display flush handles backpressure. These
changes preserve damage tracking and require no polling or synthetic frames.

The r13 build uses libdisplay-info 0.4.0. The accompanying
`pinecone-libdisplay-info4` APK ships the two ABI 4 runtime filenames from
the Alpine package. The pinned standalone wlroots keeps ABI 3. Install both
r13 and the compatibility APK when updating an existing image.

Each output queues one normal-priority GLib source when wlroots reports a
frame. The callback coalesces notifications that arrived during dispatch,
checks the output is enabled and has no pending flip, and paints once.
Output teardown cancels the source. Shell slides use elapsed monotonic
time, update the final margin in the last tick, and flush the client.
A constant positive reservation limits damage to the old and new layer
bounds. A change to the reservation requires whole-output damage.

Phoc's version 2 presentation trace includes optional guest monotonic
timestamps in microseconds. Read `readyUs` to `dispatchUs` as the repaint
queue wait and `dispatchUs` to `renderUs` as callback and preparation time.
`commitUs` precedes the backend call. `commitReturnUs` follows a successful
return when the presentation event is still outstanding. `flipUs` records
the backend timestamp only if it falls between commit and callback.
The backend may report a flip before commit returns. Never add those two
durations or interpret the callback as host display scanout.

Run the following on an Alpine builder with the Phoc build dependencies
and Bash. The second test uses two real Wayland clients over local sockets.

```sh
bash scripts/run-session-launcher-osk-regressions.sh
bash scripts/run-wlroots-wakeup-regressions.sh /path/to/phoc-0.57.0.tar.xz
```

For a Duo unlock trace, compare the touch-down `guestUs` with the first
same-epoch presentation whose `renderUs` follows that touch. A frame that
was already rendering can present almost immediately. Check the Home grid
separately, since the first new frame can show the pressed button.

### Simulator presentation and dispatch

The simulator build applies `native-presentation.patch` to Kernarium.
The Metal draw claims a pending generation before asking for a drawable,
then samples the newest content after the wait. CPU updates accumulate a
bounding rectangle. The draw copies its rows under the framebuffer lock
and releases both locks before requesting or updating a texture. The
single in-flight command retains its source. Recording uses a separate
snapshot. A missing drawable triggers at most one retry for that generation.

Run the following against a patched checkout on Apple Silicon.

```sh
gpu=.build/alpine-native/Kernarium/darwin/device/gpu
clang++ -std=c++20 -O2 -I "$gpu" -I "$gpu/../vhost_user" \
    "$gpu/scanout_framebuffer.cpp" scripts/native-kernel/scanout-upload-contracts.cpp \
    -o /tmp/pinecone-scanout-test
/tmp/pinecone-scanout-test
```

The native interpreter keeps up to 256 distinct validated links across
64-link slices. A full list retains its first 192 entries and makes room
for 64 more. Interrupt checks, live revocation checks, instruction budgets
and observer boundaries are independent of this capacity. Run
`hot-stream-contracts --benchmark-bindings` in the native C engine test
work directory to measure two-instruction rings with 16 to 320 branches.

### Native raster operations

Build the guest library with `scripts/build-pinecone-pixman-library.sh` before
assembling the Alpine disk. The library probes the runtime once during startup
on UML. The ARM64 interpreter recognizes a private SVC only with the matching
version signature from `scripts/native-kernel/raster-abi.h`. On an older
runtime, the probe fails and Pixman keeps its standard implementation.

After clipping, eligible 32-bit fills, copies and source-over blends use
tiles up to 1,024 pixels wide and 16 rows tall. Solid opacity and A8 coverage
are supported. Separate probes check for nearest-neighbor and bilinear
scaling. Older runtimes can continue accelerating unscaled rectangles. The scaler
handles positive, axis-aligned transforms of 32-bit RGB and premultiplied
ARGB images, including solid opacity. Both the input span and output row
must fit within 1,024 pixels, including the neighboring pixel used for
bilinear filtering. Pixman handles out-of-bounds sampling, complex filters,
rotations, overlapping storage and unsupported formats.

The guest transforms the first pixel center of each clipped rectangle
using Pixman. Nearest-neighbor sampling subtracts one fixed-point unit to
resolve exact ties toward the lower sample. Bilinear sampling subtracts
half a pixel and combines four neighbors with seven fractional bits per
axis. The native runtime receives the two 16.16 steps
and the fractional origin for each tile. It gathers a row before reusing
the regular blend, so tiles and partial repaints sample the same pixels.

Each tile uses the calling process's memory permissions. The host resolves every source and destination
page before writing any pixels, so the guest can retry a faulting tile without
applying a blend twice. The host checks translated addresses for aliasing
and writes directly to disjoint spans. It stages the tile if a store could
clobber a later input or a destination pixel straddles a page. Unmasked
solid fills reuse one row.

On little-endian ARM64, NEON processes four pixels at a time. Each opacity
and source-over multiplication rounds separately to match Pixman. Scalar
code handles tails. The interpreter restores FPSR after the operation so a
saturating channel addition cannot change the guest's cumulative saturation
flag.

Run `scripts/native-kernel/test-raster.sh` with a reference Pixman installation
and pkg-config to compare output across formats, masks, scaled and clipped
surfaces, page boundaries and padded rows. The CPU contracts in `test-c-engine.py` also exercise the probe,
ordinary SVC handling, fault addresses, restart behavior and FPSR preservation.
See [the Duo raster measurements](../experiments/graphics-responsiveness/2026-12-24-raster/duo-raster.md)
for the tile benchmark and compositor trace replay.

Pinecone places its working overlay under `Documents/NativeKernelState/alpine`.
The pinned native guest formats the writable layer at boot. Keep files you
want to retain outside this overlay. The full-system disk is independent.

Staging copies storage, records hashes and refuses to overwrite an existing
guest directory. It rejects
binaries positively identified as containing the retired Pinecone userspace CPU
adapter. `artifacts.py verify-runtime /path/to/framework/executable` performs
that check without copying images; it does not establish SDK or API compatibility.
The Simulator framework packaging helper applies the same check. Staging checks
input existence. Guest image compatibility and runtime API compatibility are
checked when the runtime opens the guest.

Use `schemaVersion` 1 and `guest` set to `alpine`. Paths in
`rootfsPath` and `overlayPath` are relative to the
guest directory. `runtimeExecutablePath` names `FrameworkName.framework/Name`
for packaged frameworks, resolved through the application's Frameworks directory.
The staging option `--absolute-runtime-path` keeps a local executable path for
macOS experiments. `upstreamRevision`
records the source revision used for the integration.

At launch Pinecone checks the optional `PINECONE_NATIVE_KERNEL_ASSETS`
directory, then `Documents/NativeKernel` and the bundle's `NativeKernel`
directory, in that order. Each root should contain `alpine/manifest.json`.
With no manifest it boots the bundled full-system guest. If a selected
manifest is invalid, Pinecone shows a boot error. The app build accepts
`PINECONE_NATIVE_KERNEL_ASSETS` and `PINECONE_NATIVE_KERNEL_FRAMEWORKS` together to embed the staged storage and
fully sliced runtime plus dependency frameworks. Its embedding helper validates
platform slices, verifies the Alpine runtime and signs the copied frameworks.
A staged native guest always uses the native path. Native iOS builds require
signing profiles that allow the increased memory limit and extended virtual addressing entitlements.

## Provenance

Kernarium is distributed under GPL-2.0-or-later, with file-specific licences
recorded by upstream SPDX headers and `LICENSES/`. The compatibility patch derives
from GPL-2.0-or-later upstream files and retains that licence. The accompanying
licence text is in `scripts/native-kernel/LICENSE.upstream`. The Swift integration
uses Kernarium's public runtime API. Any distributed runtime, kernel and dependency
frameworks must carry their corresponding source and notices as required by their
licences. No upstream binaries or guest images are checked into Pinecone by these
helpers.

Upstream documentation and source are available at
[imxieyi/Kernarium](https://github.com/imxieyi/Kernarium/tree/93b26e2c51e10bbdc3281841cf634c44306688dd).

## C execution comparison

The benchmark-only [matched C/Kernarium contract](c-native-kernel-comparison.md)
runs both interpreters against identical native UML mappings and guest bytes.
Use the comparison for CPU behavior. Verify end-to-end Alpine startup separately.

The native C adapter keeps up to 32 resident address-space owners,
with an immediate reuse path for the already selected owner. This policy lives
in the private `scripts/native-kernel/c-engine-generation-policy.hpp`; it does
not change the public ARM64VizCore CPU or cache-snapshot ABI. Each owner retains
its own decoded cache, native lease context and source-publication stamps.
Eviction still recycles an inactive cache, and every run resets borrowed RAM
pointers and exclusive state. Measure memory and reuse on the target device.

Aggregate diagnostics include a bounded 128-generation
shadow MRU predicting misses at capacities 16, 24, 32 and 64. It uses complete
numeric generation identifiers only as telemetry, never as code identity or a
translation-safety proof. `shadow_events` counts successful owner selections,
including replacement selections after a failed lease admission;
`shadow_lifetime_resets` distinguishes those replacements. The original
`generation_recycle` total remains, with separate `capacity_evictions`,
`generation_replacements`, `begin_failures` and immediately captured
`last_begin_errno`. The adapter reports totals periodically and on shutdown.
It omits guest register and memory dumps. CPU receipts verify the compiled
generation-policy marker and hash the private policy header. Rebuild older
runtime frameworks before staging them.
