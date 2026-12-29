# Pinecone on iOS

Use [MobileOSHost.xcodeproj](MobileOSHost.xcodeproj/) and the `MobileOSHost`
scheme for **Pinecone** (`me.gmoran.pinecone`) on both iPhone and Simulator.
Switch destinations in Xcode to select the matching native frameworks.
It connects the Alpine desktop to a Metal view, a serial terminal, touch
and keyboard input. Start with [how Alpine boots](../../../README.md#how-alpine-boots)
to choose the assets you need.

Use Xcode on an Apple silicon Mac. The host targets iOS 17+, but the
current native frameworks require iOS 26.2 or later on both destinations. Run commands below
from the **repository root**.

## Interpreter dependency

Run `git submodule update --init --recursive` at the repository root before
opening Xcode. The app gets Pinecone64 through the local `Dependencies/Canopy` Swift package.
Adding a second copy of the XCFramework is unnecessary.
The native kernel also compiles Pinecone64's C sources into its own runtime.
Rebuild and restage that framework after updating the engine.

## Native kernel assets

A native build needs a runtime and its graphics frameworks for the destination,
an Alpine base filesystem and a separate disposable overlay seed. If you have
a complete staged set, skip to [embedding](#embed-the-assets).

### Prepare iPhone and Simulator frameworks

The build helper takes a dedicated runtime source checkout and an
extracted Linux 6.18 ARM64 kernel bundle with 4 KiB pages. The bundle must
contain `kernel-artifact.json` and `kernel/vmlinux` with the matching bridge
ABI. Supply the matching aarch64 boot archive as well. The full-system
`Image` and initramfs use a different boot interface.

Install Git, Python 3, CMake 3.27+, Ninja, Meson, pkg-config, Autoconf,
Automake, bison, flex and rsync. The dependency builders also use Python's
Mako, packaging and PyYAML modules. Substitute local paths for the kernel
bundle and archive before running these commands.

```sh
src="$PWD/.build/alpine-native/runtime-source"
kernel=/path/to/extracted-kernel-bundle
stage="$PWD/.build/alpine-native"
export UML_BOOT_BASE_ARCHIVE=/path/to/uml-boot-base-aarch64.cpio.gz
python3 scripts/native-kernel/artifacts.py source "$src"
```

For the Pinecone Alpine boot archive (`pinecone-alpine-r1`), apply its
[boot archive definition](../../../scripts/native-kernel/alpine-boot-base.patch)
once in the fresh checkout before checking the inputs.

```sh
git -C "$src" apply "$PWD/scripts/native-kernel/alpine-boot-base.patch"
scripts/native-kernel/build-simulator.sh "$src" "$kernel" --preflight
scripts/native-kernel/build-simulator.sh "$src" "$kernel" --device --preflight
```

Preflight reads the pinned revision, kernel inventory, boot archive digest
and dependency directories. A fresh checkout can report missing GPU and
network libraries. The build below prepares those dependencies. Resolve any
source, archive or kernel mismatches first. To reuse verified dependencies
from another location, set `UML_APPLE_GPU_DEPENDENCY_PREFIX` and
`UML_IOS_NETWORK_DEPENDENCY_PREFIX` before preflight and use
`--skip-dependencies` on the build. If you set these overrides, change both
prefixes when switching SDKs.

```sh
scripts/native-kernel/build-simulator.sh "$src" "$kernel" --output "$stage/simulator"
scripts/native-kernel/build-simulator.sh "$src" "$kernel" --device --output "$stage/device"
```

Both builds use the same runtime checkout, Linux kernel, boot archive and
Pinecone64 sources. Each writes frameworks and build receipts under its own
directory. The device build also includes `KosmicKrisp.framework`.

### Stage the Alpine disks

Use a [prepared Alpine root filesystem](../../../README.md#building-the-guest).
Stage the disks once for both destinations. This example uses the Simulator
runtime to validate the manifest and makes a blank 1 GiB sparse overlay seed.
If only the iPhone frameworks are available, use `device` in the runtime path.

```sh
stage="$PWD/.build/alpine-native"
runtime="$stage/simulator/frameworks/KRuntime_6_18_4K.framework/KRuntime_6_18_4K"
(
  set -eu
  python3 scripts/native-kernel/artifacts.py verify-runtime "$runtime"
  seed=$(mktemp -d)
  trap 'rm -f "$seed/overlay.img" && rmdir "$seed"' EXIT
  mkfile -n 1g "$seed/overlay.img"
  python3 scripts/native-kernel/artifacts.py stage --guest alpine \
    --runtime "$runtime" --rootfs artifacts/linux-shell/out/rootfs.ext4 \
    --overlay "$seed/overlay.img" --state-identifier alpine618duo \
    "$stage/NativeKernel/alpine"
)
```

The staging tool checks the interpreter build, copies the disks, marks the
ext4 base read-only and records hashes in `provenance.json`. The destination
`NativeKernel/alpine` must be new. For an update, stage to a separate location
and keep the matching frameworks and disks together. The guest reformats
the overlay on boot. [Storage behavior](../../../README.md#storage-and-updates)
differs between the two kernels.

### Embed the assets

The [embedding script](scripts/embed-native-kernel.sh) uses these paths under
`.build/alpine-native/` for a normal Xcode build.

| Xcode destination | Alpine files | Native frameworks |
| --- | --- | --- |
| iPhone | `NativeKernel/alpine/` | `device/frameworks/` |
| Simulator | `NativeKernel/alpine/` | `simulator/frameworks/` |

Xcode checks the selected runtime against the current interpreter sources
and staged binary hashes. When both SDKs are staged, their Linux kernel
hashes must match. Missing inputs or stale frameworks fail the build so a
normal reinstall cannot silently switch to full-system emulation. Rebuild
the affected frameworks after updating Pinecone64. The staged files live
in the ignored `.build` directory and must be prepared again if removed.

Custom staging locations require both `PINECONE_NATIVE_KERNEL_ASSETS` (the
parent of `alpine/`) and `PINECONE_NATIVE_KERNEL_FRAMEWORKS` (the selected
SDK's frameworks directory) as absolute Xcode build settings. Custom paths
skip the default build receipt checks. All builds validate framework
platforms, the runtime marker, manifest and disk paths before embedding
and signing with the app's selected identity.

## Full-system assets

The checked-in project lists these generated resources from
`artifacts/linux-shell/out/` in its Copy Bundle Resources phase.

| File | Role |
| --- | --- |
| `Image` | ARM64 Linux kernel |
| `initramfs-minimal-ttyinit.cpio` | Mounts the root disk and starts guest init |
| `rootfs.ext4` | Seeds the writable Alpine disk |
| `rootfs.ext4.sha256` | Identifies the bundled disk across app updates |

For this boot path, [build the guest](../../../README.md#building-the-guest)
and keep all four files together. The app selects full-system boot when
[manifest discovery](../../../README.md#how-alpine-boots) finds no native manifest.

The [XcodeGen spec](project.yml) makes the full-system resource group optional.
If you are building only the native app and the checked-in project references
absent files, regenerate with the full-system output directory absent. Run
the same command after adding those resources back or changing the spec.
Regeneration rewrites the project, so save any local signing settings first.

```sh
(cd Apps/iOS/MobileOSHost && xcodegen generate --spec project.yml)
```

## Full-system graphics

The bundled Alpine kernel translates Pinecone's 2D batch resource IDs only
when the guest sees a 2D virtio GPU. Advertising VirGL can cause the driver
to skip that translation and report `response 0x1203 (command 0x207)`.
Pinecone's build phase keeps optional VirGL frameworks out of this app,
including on incremental builds. The default path still uses Metal for
accelerated 2D operations and framebuffer presentation. Native kernel builds
keep their own Mesa frameworks.

For a **different guest image that supports standard VirGL**, stage the
[renderer frameworks](../../../docs/virgl-metal-bridge.md) and set
`PINECONE_GUEST_VIRGL=YES` as an Xcode build setting. Leave it unset for
the bundled image. Pinecone enables Metal scanout when VirGL is available,
waits for the producer on the GPU, and presents the texture directly.
Frames with a separate cursor or no compatible texture use the framebuffer
path. Run `sh Apps/iOS/MobileOSHost/scripts/test-guest-graphics.sh` to check
fresh and incremental packaging.

The target is **30 FPS**. The display link requests 60 Hz while work is
pending and pauses when idle. In the full-system performance log,
`budget30=90/100` means 90 of the last 100 intervals between completed
presentations were within 33.3 ms. The window tracks up to 120 timestamps
and resets after a gap longer than one second. These timestamps measure host
completion. Physical panel timing requires a separate measurement.

## Build and launch

Open [MobileOSHost.xcodeproj](MobileOSHost.xcodeproj/), select the
**MobileOSHost** scheme and choose **Release** for Run. On a physical device,
select a development team and a provisioning profile supporting the increased
memory limit and extended virtual addressing
[entitlements](Sources/Pinecone.entitlements). Connect and unlock the iPhone,
select it as the run destination and press Run.

For Simulator, boot the desired device in Xcode. Replace `booted` with a
specific device UUID if more than one Simulator is running.

```sh
host=Apps/iOS/MobileOSHost
xcodebuild -project "$host/MobileOSHost.xcodeproj" -scheme MobileOSHost \
  -configuration Release -destination 'generic/platform=iOS Simulator' \
  -derivedDataPath "$host/.DerivedData" CODE_SIGNING_ALLOWED=NO build
app="$host/.DerivedData/Build/Products/Release-iphonesimulator/Pinecone.app"
xcrun simctl install booted "$app"
xcrun simctl launch booted me.gmoran.pinecone
```

## Check the desktop

1. Open the host terminal. On the native path, look for `Pinecone Alpine: native kernel`.
   On the full-system path, look for the mount message for `/dev/vda`.
   A `Phosh ready after` line signals shell startup.
2. Switch to the desktop and unlock Phosh. On either display path, tap the
   sliders in the top-left corner for host controls. The iOS keyboard and
   the guest's on-screen keyboard are separate.
3. On iPhone Duo, open Calculator on the closed cover and enter a number.
   Unfold, rotate and close the device. Confirm that the value survives and
   the keypad responds at its new coordinates.

The native view fills the cover screen and keeps controls inside the safe
area. It cancels active contacts during a resize and fits the last frame
until the guest changes modes. Live resizing requires the patched Phoc
virtual connector and `scale = 1` under `[output:Virtual-1]` in
`/etc/phosh/phoc.ini`, with no fixed resolution.

Brief interruptions pause native presentation and cancel touches. Entering
the background requests guest suspension. Returning to the foreground resumes
presentation. Suspension does not make the temporary overlay persistent.

## Troubleshooting

| Symptom | Check |
| --- | --- |
| Missing resource at build time | Compare Copy Bundle Resources with the four files above. Regenerate the project when the resource set changes. |
| Wrong boot path | Check the launch environment, Documents and bundle in [discovery order](../../../README.md#how-alpine-boots). The first matching manifest wins. |
| Native boot fails | Check the first host error, the framework platform and minimum OS, the runtime revision, read-only base and separate writable overlay. |
| Native boot fails after a forced stop | Fully close and reopen Pinecone before starting a new session. |
| Shell works but the desktop does not appear | Check the serial output for Phoc or Phosh errors. From an idle guest shell, run `start-pinecone-phosh` if the session has exited. |
| Simulator input looks delayed | Inspect `Library/Caches/pinecone-uart.log` in the app's data container and compare input with the first frame rendered after it. |

Full-system diagnostics include `pinecone-performance.log` and
`pinecone-performance.json` in `Library/Caches`. For resource tests,
`PINECONE_GUEST_MEMORY_MB` accepts 128–1,024 MiB on device or 128–2,048 MiB
in Simulator. `PINECONE_VCPU_COUNT` accepts 1–8. These settings apply to the
full-system VM. Compare runs with the same guest, viewport and CPU count.
