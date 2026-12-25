# Pinecone

Pinecone is an internal iOS hardware test harness for arm64viz.
The app starts Alpine Linux directly. The bundled full-system build loads Phosh
and presents a full-screen desktop and a PL011 `ttyAMA0` terminal. With staged assets,
Kernarium hosts Alpine with a native Linux kernel.

It does not replace iOS, alter the device boot chain, use private entitlements,
or escape the application sandbox.

## What It Tests

- ARM64VizCore running on iPhone hardware.
- `LinuxDirectBootAdapter` loading an ARM64 Linux `Image`.
- Generated binary FDT address and size.
- Minimal initramfs handing off to the persistent Alpine root and its shell.
- Bundled ext4 `rootfs.ext4` attached through virtio-mmio block for the
  persistent-root track.
- Live PL011 output and receive injection from the SwiftUI terminal.

## Runtime Boundary

Swift is the native iOS container, VM bridge, and host shell surface. The guest
runtime is the bundled open Linux shell image:

- `artifacts/linux-shell/out/Image`
- `artifacts/linux-shell/out/initramfs-minimal-ttyinit.cpio`
- `artifacts/linux-shell/out/rootfs.ext4`

The app seeds a writable `rootfs.ext4` copy under Application Support and boots
the persistent-root path:

```text
console=ttyAMA0 root=/dev/vda rw rootwait rdinit=/init earlycon=pl011,mmio32,0x9000000 loglevel=7 ignore_loglevel print-fatal-signals=1 printk.time=1
```

The host also passes the current Unix time. Display opens automatically,
and Phosh launches when the shell is ready. The controls still provide access
to the boot console.

The terminal view prints guest UART output only. Host status, step count, and
errors stay outside the console stream.

### Native kernel runtime

Pinecone looks for `NativeKernel/alpine/manifest.json` in Documents and
the app bundle. When found, Pinecone starts Alpine through Kernarium.
If validation or loading fails, Pinecone shows a boot error. A build with
no staged manifest runs the bundled ARM64 machine. Simulator development
can point `PINECONE_NATIVE_KERNEL_ASSETS` at the staging root.

The native runtime receives a live Metal view attached to Pinecone's window.
The existing terminal and display controls switch the visible surface. Console
output, console input, touch cancellation, multitouch and keyboard events use
the runtime API. The runtime's guest graphics stack owns rendering into its
Metal view. Pinecone stores the native overlay under
`Documents/NativeKernelState/alpine`. The native guest formats the overlay at
boot. The bundled full-system VM keeps its own persistent root disk.

On iPhone Duo, launch Pinecone on either screen. Folding or unfolding
resizes the running desktop. The host fits the last frame during the
transition and cancels touches that began in the old coordinate space.
The closed display uses the whole cover in either orientation. Tap the
sliders at the top left of the native display to open the controls.
The expanded menu and terminal stay inside the safe area. With less
vertical space the actions use two columns. The system keyboard reduces
the available workspace.

Live guest resizing requires Phoc 0.57.0-r13 and a Virtual-1 profile with
scale 1 and no pinned mode. Earlier guests may keep their original mode.
See [native display testing](../../../docs/native-kernel.md#resizing-the-native-display).

An inactive scene cancels guest contacts and holds GPU submissions. Alpine
keeps running through brief interruptions. Entering the background requests
resident guest suspension on a serialized task. The GPU stays gated until
the scene is active again. Only the terminal view observes serial output.
Stop waits for outstanding lifecycle operations before Alpine can restart.
The runtime reports suspension and guest storage confirmation separately.
An unsuccessful suspension appears as a host error. If UIKit expires the background task, an immediate GPU
hold completes before Pinecone ends that task.

Simulator builds automatically use the staged `NativeKernel/alpine` and
`frameworks` directories under the repository's `.build/alpine-native/simulator`.
The simulator assets are never selected automatically for a device build.
To embed from a different location, set both
`PINECONE_NATIVE_KERNEL_ASSETS` and `PINECONE_NATIVE_KERNEL_FRAMEWORKS`. The
framework directory must contain the runtime and its complete set of sliced
dependencies for the selected Apple platform. The build validates each
framework's platform before embedding and signing it. Device provisioning must
support the increased memory limit and extended virtual addressing entitlements
declared in `Sources/Pinecone.entitlements`.

Embedding preserves sparse guest disk files. A receipt identifies the exact
guest resources and frameworks owned by the native embedding step. Removing
both the manual configuration and the staged manifest removes those owned artifacts on the next build,
so a reused build directory does not retain stale native assets.

Artifact preparation and upstream attribution are described in
[`docs/native-kernel.md`](../../../docs/native-kernel.md).

## Build

### Current Physical-Device Test Configuration

- The full-system path runs the kernel and applications through Pinecone's C
  interpreter. The on-screen **C interp** counter counts guest instructions.
- The full-system VM defaults to two parallel vCPUs and 384 MiB of RAM on
  physical devices or 1024 MiB in Simulator.
- The native runtime runs Linux as host code and Alpine userspace through
  Pinecone's C interpreter. Prepared streams and the fixed-register loop run
  automatically on eligible blocks.
- The full-system interpreter uses ACE on eligible translated blocks. Each
  vCPU saves its own plans at Phosh readiness, on backgrounding and on stop.
- Detailed diagnostics and interaction tracing run automatically. Full-system
  metrics and sampled profiles live in Library/Caches. Simulator also stores
  local UART output and framebuffer snapshots. Account for these writes when
  comparing performance across builds.
- New image builds require the patched Alpine packages, including Phoc r13,
  wlroots r7 and musl r12. Existing images can still boot with their installed
  packages.

Use the **MobileOSHost** scheme in **Release**, select your development team and
iPhone, then Run. The app's identifier remains `me.gmoran.pinecone`. No special
launch environment is required. Both execution routes use interpretation.

Metal prewarming, shared scanout on compatible devices, SHM snapshots,
direct foreign-buffer fills and small-composite CPU rendering run automatically.
Rebuild the guest image after changing guest components. The session launcher
probes the accessibility bus and UPower prerequisites before using them.

An updated bundled rootfs seeds a new writable guest disk on first launch. The
previous writable disk is retained as `rootfs.previous.ext4`; this is not an
in-place package upgrade and only one previous disk is retained. Do not uninstall
the app if you need its existing guest files. Allow storage for the bundled,
current, and previous images.

For ARM64VizCore boot, the generated image and `rootfs.ext4.sha256` must both be
included in Resources. The project includes the four full-system guest files when
present, so building with native runtime assets also works in a checkout without
the full-system images.
Changing the checksum causes existing installations to recognize the new image.
To rebuild the guest from the current source/package overlays:

```sh
bash scripts/build-pinecone-wlroots.sh
bash scripts/build-pinecone-phoc.sh
bash scripts/build-pinecone-musl.sh
PINECONE_CACHE_LIMA_INSTANCE=pinecone-builder bash scripts/build-arm64-rootfs-image.sh
```

Run these from the repository root after preparing the other [guest dependencies](../../../README.md#building-the-guest).

### Xcode

Regenerate the project after changing `project.yml`:

```sh
xcodegen generate --spec project.yml
```

Build without signing for source validation:

```sh
xcodebuild -project MobileOSHost.xcodeproj -scheme MobileOSHost -destination generic/platform=iOS CODE_SIGNING_ALLOWED=NO -derivedDataPath .DerivedData build
```

To install on a real iPhone, open `MobileOSHost.xcodeproj` in Xcode, select
your development team, select a connected device, and run the app with normal
Apple developer signing.
