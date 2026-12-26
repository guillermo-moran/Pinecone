# Pinecone on iOS

The `MobileOSHost` scheme builds **Pinecone** (`me.gmoran.pinecone`).
It connects the Alpine desktop to a Metal view, a serial terminal, touch
and keyboard input. Start with [how Alpine boots](../../../README.md#how-alpine-boots)
to choose the assets you need.

Use Xcode on an Apple silicon Mac. The app targets iOS 17+. Check the minimum
OS of every native framework against the destination. Run commands below
from the **repository root**.

## Interpreter dependency

Run `git submodule update --init --recursive` at the repository root before
opening Xcode. The app gets Pinecone64 through `ARM64VizCore` and Swift
Package Manager. Adding a second copy of the XCFramework is unnecessary.
The native kernel also compiles Pinecone64's C sources into its own runtime.
Rebuild and restage that framework after updating the engine.

## Native kernel assets

A native build needs a runtime and its graphics frameworks for the destination,
an Alpine base filesystem and a separate disposable overlay seed. If you have
a complete staged set, skip to [embedding](#embed-the-assets).

### Prepare Simulator frameworks

The Simulator helper takes a dedicated runtime source checkout and an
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
stage="$PWD/.build/alpine-native/simulator"
export UML_BOOT_BASE_ARCHIVE=/path/to/uml-boot-base-aarch64.cpio.gz
python3 scripts/native-kernel/artifacts.py source "$src"
```

For the Pinecone Alpine boot archive (`pinecone-alpine-r1`), apply its
[boot archive definition](../../../scripts/native-kernel/alpine-boot-base.patch)
once in the fresh checkout before checking the inputs.

```sh
git -C "$src" apply "$PWD/scripts/native-kernel/alpine-boot-base.patch"
scripts/native-kernel/build-simulator.sh "$src" "$kernel" --preflight
```

Preflight reads the pinned revision, kernel inventory, boot archive digest
and dependency directories. A fresh checkout can report missing GPU and
network libraries. The build below prepares those dependencies. Resolve any
source, archive or kernel mismatches first. To reuse verified dependencies
from another location, set `UML_APPLE_GPU_DEPENDENCY_PREFIX` and
`UML_IOS_NETWORK_DEPENDENCY_PREFIX` before preflight and use
`--skip-dependencies` on the build.

```sh
scripts/native-kernel/build-simulator.sh "$src" "$kernel" --output "$stage"
```

This writes the runtime, graphics dependencies and build receipts under
`$stage`. For a physical iPhone, start with a separate set of **iphoneos**
frameworks. The Simulator helper produces **iphonesimulator** binaries only.

### Stage the Alpine disks

Use a [prepared Alpine root filesystem](../../../README.md#building-the-guest).
Set `stage` to the directory containing the destination's `frameworks/` folder.
This Simulator example makes a blank 1 GiB sparse file as the overlay seed.

```sh
stage="$PWD/.build/alpine-native/simulator"
runtime="$stage/frameworks/KRuntime_6_18_4K.framework/KRuntime_6_18_4K"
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

The [embedding script](scripts/embed-native-kernel.sh) checks
`.build/alpine-native/simulator/` during Simulator builds. If it finds
`NativeKernel/alpine/manifest.json` there, it also loads `frameworks/`
from the same staging root.

For **iPhone**, or for a different staging directory, set both Xcode build
settings for the chosen SDK. Use absolute paths. The paths below assume
`STAGE` is a user-defined Xcode build setting pointing to your staging directory.

| Build setting | Value |
| --- | --- |
| `PINECONE_NATIVE_KERNEL_ASSETS` | `$(STAGE)/NativeKernel` |
| `PINECONE_NATIVE_KERNEL_FRAMEWORKS` | `$(STAGE)/frameworks` |

The build checks the platform of each framework, the runtime's interpreter
marker, the manifest and the disks before copying them into the app. Signing
uses the app's selected identity. Setting a launch environment variable alone
does not embed a framework.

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
2. Switch to the desktop and unlock Phosh. On the native display, tap the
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
