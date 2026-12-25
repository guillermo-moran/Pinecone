# Architecture

Pinecone runs Alpine Linux. This diagram shows how the full-system VM boots
the kernel and presents its devices. The [native kernel](native-kernel.md)
uses a separate runtime behind the same iOS controls.

## Core Model

```mermaid
flowchart LR
    Boot["GuestBootAdapter"] --> Config["BootConfiguration"]
    Boot --> Load["load(into:)"]
    Load --> VM["VirtualMachine"]
    VM --> RAM["PhysicalMemory"]
    VM --> MMIO["MMIOBus"]
    VM --> IRQ["InterruptController"]
    VM --> CPU["CPUState"]
    VM --> Backend["VirtualMachineBackend"]
    Backend --> Stop["RunResult"]
```

## ARM64 VM Architecture

Each vCPU has its own architectural state, instruction cache and execution
context. `ParallelVCPUCluster` coordinates the secondary workers. They share
physical memory, devices and interrupt state with the primary CPU.

`SoftwareARM64Backend` executes guest code through Pinecone's C interpreter.
The iOS full-system host uses the native-only interpreter policy. Its
**C interp** counter tracks guest instructions executed in C. The optional
native Linux kernel has a separate runtime and does not use that counter.

## Virtual CPU And Memory

Guest CPU state includes general registers, PC, SP, status flags and system
registers. The interpreter translates guest virtual addresses and caches
translations. The VM routes physical addresses in `PhysicalMemory.range` to
RAM and dispatches device accesses through the MMIO bus.

## MMIO Device Framework

`MMIODevice` has a name, an address range, and typed `read` / `write` methods.
`MMIOBus` rejects overlapping ranges and computes device-relative offsets. The
framework includes simple models for:

- UART output
- Framebuffer memory
- Touch input registers
- Block storage control/data registers
- Network packet queues

The devices are intentionally generic. They are not models of proprietary
hardware.

## Interrupt Controller

`InterruptController` exposes pending, enabled, acknowledged, and active-line
state. `SimpleInterruptController` is a deterministic GIC-style line controller
used by the software backend. `VirtualGIC` provides a small MMIO surface for
distributor enable/pending registers and CPU-interface acknowledge/EOI
registers. The ARM generic timer asserts the physical timer line when
`CNTP_CTL_EL0` and `CNTP_CVAL_EL0` indicate a due, unmasked timer.
`VirtualUART` models PL011-style raw, masked, and clear interrupt registers for
TX-ready and RX FIFO events.

## Virtio MMIO Devices

`VirtualVirtIODevice` provides a shared virtio-mmio register surface for block,
network, input, and display/GPU device IDs. It supports discovery registers,
feature selectors, queue setup registers, status reset, interrupt status/ack,
device config space, and disk-image staging into the virtio block backing
store. The guest uses descriptor queues for block I/O, network packets, input
and graphics. The host publishes completed buffers and signals the appropriate
interrupts through the virtual interrupt controller.

## Device Tree And Boot Configuration

`BootConfiguration` describes RAM, CPU count, boot arguments, entry point, and
device descriptors. It can render a DTS-style text tree for open guests or for
debugging boot handoff state.

`FlattenedDeviceTree` emits binary FDT blobs for the full-system Linux boot path.
The generated tree includes `/chosen`, RAM, CPUs, aliases, and the current
generic MMIO devices. When an initrd is supplied, the encoder adds
`linux,initrd-start` and `linux,initrd-end`.

## Adapter Registry And Planning

The metadata planner recognizes Alpine Linux boot artifacts and keeps the toy
UART and raw ARM64 adapters for diagnostics. It inspects names and sizes only.
The proprietary guest boundary rejects restricted package formats before any
adapter can claim them.

## Alpine Linux boot

The iOS host starts Alpine on launch. It uses the full-system interpreter
when no native manifest is staged. The [native kernel path](native-kernel.md)
loads a matching Linux runtime, root filesystem and writable overlay. The
choice of runtime stays fixed until the next boot.

On the full-system path, `LinuxDirectBootAdapter` loads the ARM64 kernel
`Image`, stages the initramfs, generates or accepts a binary device tree,
and sets `x0` to its address. The kernel enters masked EL1h. The initramfs
mounts the writable virtio block device as the Alpine root filesystem.

Pinecone runs two parallel vCPUs by default. The GIC routes interrupts to
waiting CPUs, and timer deadlines bound idle waits. The host observes
`ttyAMA0` for the Alpine shell prompt, runs `start-pinecone-phosh` and
switches to the display when Phosh reports readiness. The terminal and
display controls remain available while the guest runs.

`run-linux-trace` exercises the same direct boot adapter from the CLI. It
can stop at a serial marker and report CPU state, device activity and recent
exceptions. Use a separate writable copy of the disk for each run.

## Snapshot And Debug Tooling

Snapshots capture:

- CPU state
- RAM base and bytes
- UART output
- Current breakpoint list

Debug support currently includes breakpoints and instruction-step accounting.
The roadmap adds tracing, watchpoints, register diffs, and deterministic replay.
