# Pinecone

Pinecone runs an ARM64 Alpine Linux desktop inside an iOS app. **Phosh** provides
the shell, launcher and lock screen. **Phoc** composites Wayland windows. The
iOS host presents the desktop with Metal, forwards input and exposes a serial
console. Alpine runs the applications, including Terminal, Files, Calculator,
Text Editor, Settings, Firefox and Packages.

[Canopy](https://github.com/guillermo-moran/Canopy) provides the full-system VM
and devices shared with Pastel. Pinecone owns the iOS host, the native kernel
bridge and the `arm64viz` CLI. **Pinecone64** provides the Swift CPU API and the C
interpreter that executes AArch64 instructions without a JIT.

| I want to… | Start here | What I need |
| --- | --- | --- |
| Try the engine on a Mac | [Quick start](#quick-start) | Swift and the macOS SDK |
| Run ARM64 code in my app | [ARM64Interpreter](#arm64interpreter) | The Swift package |
| Model a machine or boot Linux | [Canopy](#canopy) | The package and, for Linux, guest images |
| Run the desktop on iPhone or Simulator | [iOS setup](Apps/iOS/MobileOSHost/README.md) | Xcode and staged native assets |
| Build Alpine from source | [Building the guest](#building-the-guest) | Apple silicon Mac and a dedicated Alpine builder |

> Pinecone is research software. The desktop runs as root inside the guest.
> Use trusted programs and test data. The native kernel uses a temporary
> writable layer. [Check storage behavior](#storage-and-updates) before saving work.

## Quick start

Clone recursively to get `Dependencies/Canopy` and its nested
[Pinecone64](https://github.com/guillermo-moran/Pinecone64) interpreter.
`Dependencies/Pinecone64` is a compatibility symlink to the nested checkout
for the native kernel build, its receipts and the C test harnesses.

```sh
git clone --recurse-submodules https://github.com/guillermo-moran/Pinecone.git
cd Pinecone
```

In an existing checkout, run `git submodule update --init --recursive` after
pulling changes or switching branches. SwiftPM, the native kernel build and the
C test harnesses all use this checkout. Rebuild the native runtime after
changing the C engine to update its embedded copy.

Run these commands from the repository root on macOS 13 or later with Swift
5.9 or newer and the Xcode command-line tools. The built-in program needs no
disk image, Linux kernel or iOS signing setup.

```sh
swift build -c release
swift run -c release arm64viz run-toy
swift test -c release
swift test --package-path Dependencies/Canopy -c release
```

The program prints `arm64viz toy guest` through the emulated UART, then
reports `stop=halted steps=41`. This checks instruction execution, device I/O
and the halt condition. Use `swift run -c release arm64viz --help` for the
[CLI](Sources/arm64viz/ARM64VizCommand.swift).

## Embed the emulator in another project

In Xcode, add the local package that provides the product you need. Swift
Package Manager compiles the C and Swift sources for the selected destination.
The libraries support macOS 13+ and iOS 17+. An embedded native kernel
framework can require a newer OS.

### ARM64Interpreter

Add the **Pinecone64** package and link `ARM64Interpreter` for a single `Interpreter`
or an `ARM64Machine` with 1–8 cores sharing zero-initialized RAM. Its only
package target dependency is `ARM64VizNative`. This program puts 41 in register X0, adds one and halts.

```swift
import ARM64Interpreter

let cpu = try Interpreter(memorySize: 4096)
try cpu.load([
    0xd280_0520, // mov x0, #41
    0x9100_0400, // add x0, x0, #1
    0xd440_0000  // hlt #0
])
let result = try cpu.run(maxInstructions: 100)
print(result.steps, result.reason, cpu.state[register: 0]) // 3 halted 42
```

Use `step()` for one instruction or `run(maxInstructions:)` for a bounded
slice. Inspect the stop reason before resuming. The caller handles traps,
memory faults and unsupported instructions. This API accepts raw instructions
and leaves executable loading, system calls and devices to the host.

Memory size and base address must be multiples of 4 KiB. Serialize access
to each instance. Independent instances can run concurrently. See the
[interpreter API](docs/arm64-interpreter.md) for register access, memory
operations and the program counter at each stop.

Canopy selects the interpreter in its own package manifest.

```swift
// In Package.dependencies
.package(path: "Dependencies/Pinecone64")

// In your target's dependencies
.product(name: "ARM64Interpreter", package: "Pinecone64")
```

For binary distribution, run `Dependencies/Pinecone64/scripts/build-xcframework.sh`
to archive all supported platforms.
The resulting `ARM64Interpreter.xcframework` exposes the standalone Swift API.
Pinecone uses the source package because the VM also needs low-level memory,
interrupt and system callbacks.

To upgrade the interpreter, publish the Pinecone64 revision and update its
gitlink inside Canopy. Publish Canopy, then update `Dependencies/Canopy`
in the host repositories. Rebuild native frameworks if the CPU inputs changed.

### Canopy

For a machine with interrupts, timers, guest memory and devices, link the
`Canopy` product from [the local package](Dependencies/Canopy/Package.swift).

```swift
import Canopy

let machine = try MachineFactory.makeResearchMachine()
var serial: [UInt8] = []
machine.uart.onByte = { serial.append($0) }
_ = try ToyUARTGuestAdapter().load(into: machine.vm)
let result = try machine.vm.run(maxSteps: 10_000)
print(String(decoding: serial, as: UTF8.self), terminator: "")
print(result.stopReason)
```

For Linux, attach a disk and use `LinuxDirectBootAdapter`. Your app owns the
execution loop and connects the virtual devices to its UI and storage. The
[VM API guide](docs/arm64vizcore-api.md) covers boot addresses, scheduling,
thread ownership and device I/O.

## How Alpine boots

The standard [iOS project](Apps/iOS/MobileOSHost/README.md#embed-the-assets)
embeds one Alpine image for both destinations and requires native frameworks
for the selected SDK. Missing native inputs stop the build.

At launch Pinecone looks for `alpine/manifest.json` in the configured asset
directory, then in `Documents/NativeKernel`, then in the app bundle's
`NativeKernel` directory. The first manifest selects the native kernel. A
validation or loading error stops startup and appears in the host. In custom builds without
a manifest, Pinecone loads the bundled full-system images.

| iOS host defaults | Native kernel | Full-system interpreter |
| --- | --- | --- |
| Swift product | `PineconeNativeKernel` | `Canopy` |
| Linux kernel | Host-compiled User-mode Linux (UML) | Interpreted ARM64 `Image` |
| Alpine programs | Pinecone C interpreter | Pinecone C interpreter |
| Guest resources | 2 vCPUs, 2,048 MiB | 2 vCPUs, 384 MiB on device or 1,024 MiB in Simulator |
| Serial console | `ttyS0` | PL011 on `ttyAMA0` |
| Desktop startup | Guest init launches Phosh | Host starts Phosh at the Alpine shell prompt |
| Writable storage | Temporary overlay | Persistent ext4 disk |

Both boot paths support [adaptive multicore scheduling](docs/adaptive-scheduling.md).
Set `PINECONE_ADAPTIVE_SMP=0` in the Run scheme to compare fixed scheduling.
Rebuild the native runtime to pick up scheduling changes in its interpreter.

### Native kernel

Linux runs as compiled code inside the signed app process. It handles guest
scheduling, system calls and memory management. Pinecone interprets the ARM64
userspace instructions that run Phoc, Phosh and applications. The bridge
disables JIT execution.

1. `NativeKernelArtifacts` checks the manifest schema, pinned revision and disk paths.
2. `NativeKernelSession` passes the display dimensions, CPU count, memory and
   disk configuration through the C bridge.
3. The host attaches a live `MTKView` on the main run loop and runs Linux on a
   worker. Guest init starts the desktop and leaves the console available.
4. The host forwards touch, keyboard, resize and lifecycle events. A stopped
   session must be recreated before the next boot.

The [iOS build guide](Apps/iOS/MobileOSHost/README.md#native-kernel-assets)
covers the kernel bundle, framework build, disk staging and signing. Adding
the Swift product alone supplies the session API. The runtime and guest disks
are separate build inputs.

### Full-system interpreter

The boot adapter places the kernel, initramfs and device tree in RAM and
passes the device tree address in X0. Linux starts at EL1 and brings up the
secondary CPU through PSCI. The virtual machine models the interrupt
controller, timers, serial port and virtio devices for block storage, Ethernet,
touch, display and keyboard. See the [machine layout](Dependencies/Canopy/Sources/Canopy/MachineFactory.swift)
for addresses and device registration.

The C engine caches decoded blocks. On eligible blocks, adaptive compressed
execution (ACE) groups common instruction sequences into a single dispatch.
The iOS host uses Pinecone64’s `ARM64CoreCluster` for persistent secondary
vCPU threads. Pinecone supplies device, timer and interrupt policy.
A standalone machine created with `makeResearchMachine()` defaults to one CPU.

## Building the guest

Skip this section if you already have a matching image set. A source checkout
does not include a bootable desktop. Run the host commands from the repository
root on an Apple silicon Mac.

### 1. Prepare the toolchain and kernel

The build uses Xcode, LLVM/Clang, LLD, GNU Make, libelf, Python 3, Meson,
Ninja, pkg-config, curl, patch, bsdtar, e2fsprogs, GLib utilities and
shared-mime-info. Check the script headers if your tools live outside
`/opt/homebrew`.

```sh
bash scripts/fetch-alpine-aarch64.sh
bash scripts/build-arm64-shell-kernel.sh
```

This produces the full-system kernel and initramfs files under
`artifacts/linux-shell/out/`. The root filesystem builder also uses
`initramfs-virt-ttyinit.cpio` from this step. The native kernel needs its
own compiled runtime even when it uses the same Alpine filesystem.

### 2. Build the patched Alpine packages

Use a dedicated aarch64 Alpine VM in Lima. The scripts change its APK
repositories and build environment. The wlroots builder can create
`pinecone-builder` with the repository mounted. The other builders use that VM.

```sh
export PINECONE_WLROOTS_LIMA_INSTANCE=pinecone-builder
bash scripts/build-pinecone-wlroots.sh
bash scripts/build-pinecone-phoc.sh
bash scripts/build-pinecone-phosh.sh
bash scripts/build-pinecone-gnome-control-center.sh
bash scripts/build-pinecone-glib.sh
bash scripts/build-pinecone-musl.sh
```

The desktop also requires the patched **GNOME Text Editor** APK. In the
aarch64 builder, configure `abuild` signing and install the build and test
dependencies in its [APKBUILD](scripts/alpine/gnome-text-editor/APKBUILD).
Use the source archive specified there and a new output directory.

```sh
bash scripts/build-pinecone-text-editor.sh /path/to/gnome-text-editor-50.1.tar.gz /tmp/editor-build
```

Copy the signed APK from the output's `apks/` directory into
`artifacts/alpine-packages/pinecone-gnome-text-editor/aarch64/` on the Mac.
Keep the corresponding `.rsa.pub` signing key under `artifacts/alpine-packages/`
and the private key in the builder. Use the [ABI test](scripts/test-text-editor-guest-abi.sh)
in the builder to check the executable against the assembled guest image.

The [package staging script](scripts/stage-alpine-graphical-rootfs.sh) lists
the exact required versions, including Phoc's display library. Preserve the
selected package list, signed APKs and public keys together. Alpine's rolling
repositories can change between builds.

### 3. Assemble the desktop image

Check that the builder has GTK 3 and JSON-GLib development files, a C compiler
and compatible Cairo dependencies. The Pixman cross-build needs aarch64
`musl` and `musl-dev` APKs under `artifacts/alpine-packages/edge-aarch64/`.

```sh
bash scripts/build-arm64-rootfs-image.sh
```

The builder registers packages, installs the session launcher, Packages,
patched Pixman and Cairo, generates desktop caches and checks the ext4 image.
It writes `rootfs.ext4` and `rootfs.ext4.sha256` beside the kernel. Stage a
new native base or bundle the full-system resources using the
[iOS build guide](Apps/iOS/MobileOSHost/README.md).

### 4. Check full-system boot on macOS

To check the serial shell independently of the iOS app, run this after the
Release build. Use a temporary disk so Linux can write without changing the
image you ship. The command prints a JSON trace. A successful boot reports
`uartOutputContains(arm64viz-root:~#)` as the stop reason.

```sh
(
  set -eu
  assets=artifacts/linux-shell/out
  work=$(mktemp -d)
  trap 'rm -f "$work/rootfs.ext4" && rmdir "$work"' EXIT
  cp "$assets/rootfs.ext4" "$work/rootfs.ext4"
  .build/release/arm64viz run-linux-trace "$assets/Image" \
    --initrd "$assets/initramfs-minimal-ttyinit.cpio" --disk "$work/rootfs.ext4" \
    --bootargs 'console=ttyAMA0 root=/dev/vda rw rootwait rdinit=/init' \
    --memory-mib 1024 --vcpus 2 --max-steps 3000000000 \
    --wall-clock-budget-ms 20 --total-wall-clock-budget-ms 60000 \
    --exception-storm-threshold 0 --stop-on-uart-output 'arm64viz-root:~#'
)
```

Use `prepare-linux` to inspect the handoff without running the kernel.
`dump-dts` prints the device layout and `audit-instructions` checks decoder
coverage in ARM64 ELF files or Alpine packages.

## Using the desktop

Unlock Phosh and open an app from Home. The host controls switch between
the graphical display and serial terminal, show the iOS keyboard, wake the
guest, reboot Linux or stop the VM. The Terminal app inside Phosh runs in a
Wayland window and is independent of the host's serial terminal.

**Networking.** Alpine uses virtual Ethernet. Run `pinecone-network status`
in the guest to inspect its configuration. The static setup uses
`10.0.2.15` for the guest, `10.0.2.2` for the gateway and `10.0.2.3` for DNS.
The iOS host supplies upstream connectivity.

**Packages.** Use [Packages](docs/package-manager.md) to search repositories
and preview changes, or run `apk update` and `apk add tree` in the guest.
The `.pinecone-platform` package pins the patched desktop dependencies.
Rebuild the image to update that base. A blanket `apk upgrade` can conflict
with those pins.

## Storage and updates

**Native kernel.** The host seeds `rootfs.cow` in
`Documents/NativeKernelState/alpine/`, with a subdirectory when the manifest
sets `stateIdentifier`. The guest formats this writable layer at boot. Copy
anything you need out of the guest before restarting.

**Full system.** Pinecone seeds `Application Support/Pinecone/rootfs.ext4`
and attaches it as `/dev/vda`. Files and installed packages survive ordinary
reboots. A changed bundle fingerprint starts a new disk and retains one
`rootfs.previous.ext4`. Back up important files before updating or uninstalling.
Pinecone does not merge changes between disk images or boot paths.

## Graphics and performance

Phoc composites Wayland surfaces. On the native path, patched Pixman sends
eligible fills, blends and axis-aligned nearest-neighbor or bilinear scaling
to the host CPU. The host checks guest memory permissions before writing a
tile. Unsupported transforms stay in Pixman. Metal presents the guest output.

The full-system path uses [virtio-gpu 2D commands](docs/PINECONE_GRAPHICS.md).
The host checks resources, tracks completion fences and presents damaged
regions. Eligible work runs on Metal, with a C raster backend for software
execution.

Measure CPU throughput and desktop responsiveness separately in Release builds.

```sh
swift test --package-path Dependencies/Pinecone64 -c release
swift run --package-path Dependencies/Pinecone64/examples/InterpreterBenchmark -c release InterpreterBenchmark
python3 scripts/native-kernel/test-alpine-artifacts.py
sh scripts/native-kernel/test-raster.sh
python3 experiments/graphics-responsiveness/2026-12-25-repaint/measure.py
```

The benchmark checks registers and instruction counts across seven timed
samples per workload. The artifact tests check staging and embedding. The
raster tests compare pixels with a system Pixman installation and require
pkg-config, Pixman headers and a C++20 compiler.

The [closed Duo Simulator measurements](experiments/graphics-responsiveness/2026-12-25-repaint/repaint.md)
averaged **31.14 guest FPS** across two runs of the native desktop after
the apps had been opened once. **740 of 944**
frame intervals met the 33.3 ms budget for 30 FPS. The last command replays
the analysis of saved Phoc timestamps. These callbacks measure guest frame
delivery. Physical display timing, touch latency and cold launches require
separate measurements.

## Where to work

| Area | Source |
| --- | --- |
| Swift CPU API and C execution engine | [Pinecone64](https://github.com/guillermo-moran/Pinecone64) · [Integration guide](docs/arm64-interpreter.md) |
| Machine, boot adapters and devices | [Canopy](Dependencies/Canopy/Sources/Canopy/) · [CanopyDevices](Dependencies/Canopy/Sources/CanopyDevices/) |
| Native session and C bridge | [PineconeNativeKernel](Sources/PineconeNativeKernel/) · [PineconeUMLBridge](Sources/PineconeUMLBridge/) |
| iOS UI, input and presentation | [MobileOSHost](Apps/iOS/MobileOSHost/Sources/) |
| Desktop, packages and graphics | [Guest files](scripts/rootfs/) · [APK builds](scripts/alpine/) · [Patches](scripts/patches/) |
| Regression tests | [Swift tests](Tests/) · [Native kernel tests and tooling](scripts/native-kernel/) |

When reporting an execution failure, include the boot path, image identifiers,
host and guest versions, reproduction steps, and the guest PC and opcode if
available. For a display issue, include the viewport, device or Simulator,
and the interval from input to the first relevant frame. Remove private guest
output from logs before sharing them.
