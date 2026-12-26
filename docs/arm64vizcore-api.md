# ARM64VizCore API Guide

`ARM64VizCore` is the Swift library that runs ARM64 guests and models their
memory, interrupts, and virtual devices. Initialize Pinecone64 with
`git submodule update --init --recursive`. Add the Pinecone repository as a Swift
package, link the `ARM64VizCore` product, and `import ARM64VizCore`. The package
supports iOS 17+ and macOS 13+ and requires Swift 5.9 or later. Use a Release
build for performance measurements. See the [embedding quick start](../README.md#arm64vizcore)
for a runnable UART example.

For single-CPU programs with flat memory, use the smaller
[ARM64Interpreter library](arm64-interpreter.md). Both products use the same
`CPUState` and vector register types.

Your host app supplies guest assets, schedules execution, and connects the
virtual devices to its UI and host services. The same API works in a headless
tool and in an app.

## Create a machine

`MachineFactory.makeResearchMachine(...)` creates a `ResearchMachine` with the
standard RAM map, GIC, UART, and VirtIO devices. Keep the returned machine for
the whole session. Use `machine.vm` to load and run the guest and the device
properties to exchange I/O.

| Option | How to use it |
| --- | --- |
| `memorySize` | Guest RAM in bytes. Defaults to 64 MiB. Allow room for the kernel, initramfs, device tree, and workload. |
| `virtualCPUCount` | From 1 to 8. Defaults to 1. |
| `parallelVCPUExecution` | With multiple vCPUs, `true` creates a `ParallelVCPUCluster` for secondaries. With `false`, `vm.run` schedules the vCPUs cooperatively. |
| `blockStorage`, `secondaryBlockStorage` | Attach primary and optional secondary disks. Use `FileBackedVirtIOBlockStorage` for writable raw images or provide your own `VirtIOBlockStorage`. |
| `virtioTransport` | Alpine uses the default `.mmio` transport. The platform also supports `.pci` for device tests. |
| `publishedDevices` | `.full` advertises the standard devices in the generated Linux device tree. `.linuxConsole` publishes the console-oriented subset. |
| `backend` | Defaults to `SoftwareARM64Backend`. Create a separate backend per machine. |

For custom hardware, construct `VirtualMachine(memory:mmio:interruptController:backend:virtualCPUCount:)`
and register implementations of `MMIODevice` with `MMIOBus.register(_:)` before
execution. If you generate a Linux device tree, its descriptions must match the
devices and address ranges you register.

The full-system backend uses Pinecone's C interpreter for both the Linux
kernel and userspace. In a [native kernel session](../README.md#native-kernel),
Linux runs as host code and Pinecone's C interpreter executes Alpine userspace.
See the [iOS setup guide](../Apps/iOS/MobileOSHost/README.md#native-kernel-assets)
for runtime assets and staging.

## Load a guest

| Guest | Entry point |
| --- | --- |
| Built-in demo | `ToyUARTGuestAdapter().load(into:)` loads a small program that writes to UART and halts. |
| Raw ARM64 program | `vm.loadBinary(_:at:)` writes the bytes into guest RAM. Call `vm.reset(entryPoint:)` and set any additional registers required by the program. |
| Alpine Linux | `LinuxDirectBootAdapter(artifacts:profile:bootArguments:)` stages a kernel `Image`, optional initramfs, and generated or supplied DTB. |

Boot adapters reset and set up the guest CPU. Call `load(into:)` for a
`BootConfiguration` or `loadWithResult(into:)` on the Linux adapter for the
layout and actual DTB bytes as well. The host starts execution after loading.

This example prepares a single-vCPU Linux guest with a writable ext4 disk as
`/dev/vda`. Pass an ARM64 kernel with support for the machine's VirtIO transport
and an initramfs that can mount the supplied root filesystem. The factory
attaches the disk, so the boot artifacts only need the disk size for reporting.
Choose `kernelLoadAddress` by adding the kernel header's `text_offset` to a
2 MiB-aligned guest RAM address. For an image with zero `text_offset`, the
factory's `ARM64VizMachineLayout.ramBase` is one such address.
[AArch64 Linux boot protocol](https://docs.kernel.org/arch/arm64/booting.html#call-the-kernel-image)

```swift
import ARM64VizCore
import Foundation

func prepareLinux(
    kernelURL: URL,
    kernelLoadAddress: GuestAddress,
    initrdURL: URL,
    writableRootDiskURL: URL,
    onSerialByte: @escaping (UInt8) -> Void
) throws -> ResearchMachine {
    let disk = try FileBackedVirtIOBlockStorage(url: writableRootDiskURL)
    let backend = SoftwareARM64Backend()
    backend.fallbackInterpreterPolicy = .nativeOnly
    let machine = try MachineFactory.makeResearchMachine(
        memorySize: 512 * 1024 * 1024,
        blockStorage: disk,
        backend: backend
    )
    machine.uart.onByte = onSerialByte
    let artifacts = LinuxBootArtifacts(
        kernelImage: [UInt8](try Data(contentsOf: kernelURL)),
        initrd: [UInt8](try Data(contentsOf: initrdURL)),
        diskByteCountHint: disk.count
    )
    let adapter = LinuxDirectBootAdapter(
        artifacts: artifacts,
        kernelLoadAddress: kernelLoadAddress
    )
    _ = try adapter.load(into: machine.vm)
    machine.vm.systemRegisterTraceCapacity = 0
    machine.vm.systemRegisterReadTraceCapacity = 0
    machine.vm.wallClockRunBudgetNanoseconds = 10_000_000
    return machine
}
```

Give each VM its own writable copy of a disk image. File-backed storage writes
to the supplied file. For a small in-memory image, size `blockStorageSize` for
the image and pass `diskImage` in `LinuxBootArtifacts` instead.

## Run, pause, and stop

Run the VM from one serial execution context off the UI thread. Call
`try machine.vm.run(maxSteps:)` in slices and deliver queued host input between
calls. Set `wallClockRunBudgetNanoseconds` to give the run loop a wall-time
budget as well. The VM checks the budget at execution checkpoints.

| `RunResult.stopReason` | Host action |
| --- | --- |
| `.maxSteps(...)` | Schedule another slice if the session is active. The return can also indicate a deadline or preemption. Use `result.steps` for the work reported by this call. |
| `.yielded` | The guest is waiting. Let I/O or a scheduled timer check resume it. Avoid spinning through empty slices. |
| `.halted` | End execution for the guest. |
| `.breakpoint`, `.exceptionLoop`, `.exceptionStorm`, or a diagnostic stop | Return control to the debugger or host. Inspect the stop reason, `vm.cpu`, and `result.lastException` on the VM owner. |

With parallel execution, retain `machine.parallelVCPUCluster` through the
session. After loading the guest and before the first run, call
`machine.vm.memory.beginConcurrentExecution()`. Secondary workers become
runnable when the guest starts them via PSCI. Call `checkForFailure()` between
slices to surface failures from those workers. The primary's `RunResult.steps`
covers the primary call. Use `secondaryExecutionTotals` for the secondary
workers' counters.

Stopping calls to `vm.run` pauses the primary. For a parallel machine, call
`parallelVCPUCluster.stop()` during teardown after the primary returns. This
joins the secondary workers. Build a fresh machine to restart that session.
Flush the primary and any secondary block devices with `flushStorage()` after
execution stops if the host needs to report disk persistence errors.

## Connect host I/O

| I/O | API and contract |
| --- | --- |
| Serial output | Assign `machine.uart.onByte` before execution. The callback runs synchronously on the execution path that writes the byte. With parallel vCPUs, use a synchronized buffer or hand off to the UI queue. Keep the callback short. |
| Serial input | Drain your host queue in chunks limited by `machine.uart.receiveFIFOAvailableCapacity` and pass them to `injectReceiveBytes(_:)`. Bytes beyond the FIFO capacity are not accepted. |
| Touch | Use `machine.virtioInput.enqueueTouch(x:y:isDown:)` or `enqueueTouches(_:)`. Map host coordinates to the guest display and send a release at the end of each contact. |
| Keyboard | Use `machine.virtioKeyboard.enqueueKey(code:value:)` with Linux input key codes. Send `1` for press and `0` for release. |
| Display | Read `machine.virtioDisplay.displaySnapshot(afterGeneration:)` for an owned copy of the BGRA8 pixels. Retain its `generation` to skip frames you have already seen. Use the reported `stride` and dimensions when rendering. |
| Networking | Call `machine.virtioNetwork.attachNetworkBackend(_:)` with a `VirtIONetworkBackend`. `transmit(frame:)` receives guest Ethernet frames and `receive()` supplies host frames. A backend with asynchronous input signals `onFramesAvailable`. Provide a host uplink if the guest needs external connectivity. |

For lower-copy display, use `withDisplayFrameBytes(afterGeneration:_:)` or
`displayFrameLease(afterGeneration:)`. Keep pointers inside the byte callback.
For an asynchronous consumer that uses stable storage, retain the lease until
the consumer finishes reading. When `metadata.hasStableStorage` is `false`,
copy the bytes you need during the callback or use `displaySnapshot`. Use
`onDisplayFrameCommitted` to notify your presentation loop of a new generation.
Callbacks should enqueue work and return promptly.

Implement network `receive()` as a nonblocking read from a host queue. A host
network thread should release its queue lock before calling
`onFramesAvailable`, since that callback can call `receive()` immediately.

Keep `run`, register inspection or mutation, device attachment, reset, and
snapshot operations on the VM's serial owner. Arrange configuration and
inspection that need a quiescent guest before execution starts or after it
stops. From the UI, send input through a host-owned queue and hand off committed
display frames through the snapshot or lease APIs. Serializing the primary's
calls alone does not quiesce a parallel cluster.

## Diagnose and capture state

- `SoftwareARM64Backend.executionTotals()` reports native and fallback work.
  `.nativeOnly` matches Pinecone's normal guest configuration. The backend
  defaults to `.diagnosticsOnly` when created directly, which permits Swift
  fallback.
- Add addresses to `vm.breakpoints` or call `enableInstructionTrace(capacity:)`
  and `enableMMIOTrace(capacity:)` for targeted debugging. Instruction, MMIO,
  and system-register tracing can disable decoded block execution. The Linux
  example sets both system-register trace capacities to zero to use that path.
  Catch `VMError.unsupportedInstruction(instruction:pc:)` to report the opcode
  and guest PC when the run cannot continue.
- `vm.makeSnapshot()` and `vm.restoreSnapshot(_:)` capture and restore CPU
  state, RAM, UART output, and breakpoints on a matching machine. Use a stopped
  single-vCPU or cooperatively scheduled VM. The snapshot does not capture
  disk contents, VirtIO queues, or host services, so it is suited to CPU and
  memory debugging. A full guest session would need separate device and disk
  state.

## Native C resource failures

Native code-cache allocation failures report
`AVZ_NATIVE_BLOCK_DECODE_RESOURCE_FAILURE` and
`AVZ_NATIVE_STATUS_RESOURCE_FAILURE`. These describe host storage exhaustion;
they are separate from guest translation faults and unsupported instructions.
The Swift backend surfaces them as `VMError.deviceError`. Stop the affected run
and preserve any retired prefix rather than retrying it through another executor.

## Native C floating-point environment binding

Native-kernel embeddings can opt a retained C execution context into ARM64
native FPCR/FPSR synchronization with
`avz_native_execution_context_set_native_fp_environment(context, 1)` after
loading its guest state. Loading state clears this binding. Ordinary Swift and
full-system C callers keep their existing behavior.

The embedding owner must save its host FPCR/FPSR, seed the native registers with
the guest values masked by `AVZ_NATIVE_FPCR_ENVIRONMENT_MASK` and
`AVZ_NATIVE_FPSR_ENVIRONMENT_MASK`, enable the binding, and materialize the guest
state before restoring the host registers on every exit. Local FPCR/FPSR writes
then update the native registers; FPSR reads and state stores combine native
cumulative exception flags with C's software saturation flags. Host callbacks
must preserve this environment or temporarily restore the host environment and
reseed guest state afterward.

The native qualification probe covers all four rounding modes, flush-to-zero,
divide-by-zero and invalid-operation flags, software QC preservation, explicit
FPSR clearing, binding reset, and host restoration. This is not full ARM floating
point conformance: exception traps and AFP controls are omitted, and individual
C helper implementations still require qualification for NaN payloads, signaling
NaNs, half precision, and instruction-specific edge cases. The native FPCR mask
omits trap enables so guest writes cannot accidentally enable unhandled host FP
traps. Run `scripts/native-fp-environment-harness.c` on an ARM64 host for the
focused native-reference checks.

A native owner can also bind
`avz_native_execution_context_set_cache_preserving_callbacks(context, 1)` after
load when its callbacks cannot clear, invalidate, recycle, or otherwise mutate
the C block cache or its borrowed instruction storage. This removes defensive
instruction copies and C-cache checks surrounding callbacks. It retains block
entry checks, trace-boundary checks, instruction budgets, and the default checks
for every unbound caller. Native mapping and code-publication changes still need
authoritative block checkpoints, and the native MMU owner must guarantee backing
lifetime throughout execution. This binding is cleared by register load; do not
use it for arbitrary callbacks that can call back into the C cache. External
cache invalidation between entries remains supported.
