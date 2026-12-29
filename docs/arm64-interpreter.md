# ARM64Interpreter

Run AArch64 instruction words in Swift on macOS 13+ or iOS 17+ with Swift 5.9
or newer. The library includes a cached C interpreter, a Swift register model,
and little-endian RAM shared within each machine. It requires no external
packages, guest image, operating system, display, or hypervisor.

## Add the library

Canopy pins [Pinecone64](https://github.com/guillermo-moran/Pinecone64)
at `Dependencies/Canopy/Dependencies/Pinecone64` in Pinecone. Run `git submodule update --init --recursive`
before opening Xcode. Other apps can add the Pinecone64 repository directly
and link **ARM64Interpreter**. Canopy uses the following manifest entries.

```swift
// Package dependencies
.package(path: "Dependencies/Pinecone64")

// Target dependencies
.product(name: "ARM64Interpreter", package: "Pinecone64")
```

The interpreter, tests, benchmark and Xcode project live in Pinecone64.
Use `swift test --package-path Dependencies/Pinecone64 -c release` from Pinecone to run
the interpreter tests. The VM uses the same register types and C engine.
`SystemExecutionContext` in Canopy connects each vCPU to VM memory,
system registers and scheduling checkpoints.

## Run a program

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

## Multicore execution

Use [ARM64Machine](../Dependencies/Pinecone64/README.md#shared-memory-multicore)
to run 1–8 AArch64 cores with common RAM. Set arguments, entry points and
stacks with `setState(_:for:)`. Call `run(maxInstructionsPerCore:)` for a
bounded parallel round or `run(instructionBudgets:)` to park selected cores
with a zero budget. Inspect results in core ID order.

Pinecone’s full-system VM uses the same `ARM64CoreCluster` scheduler with
its own physical memory and MMIO. `ParallelVCPUCluster` maps Linux CPU
startup, interrupts, timer deadlines and pacing onto Pinecone64 workers.
The primary runs on the host caller and each secondary keeps an independent
execution context and ACE cache.

## Execution contract

- Each `Interpreter` instance owns one CPU, its decoded block cache, and zeroed RAM. Serialize
  calls and register edits on that instance. Independent instances share no
  guest memory. Use a release build for performance measurements.
- `memorySize` and `baseAddress` must be multiples of 4096 bytes. Size must be
  positive. PC starts at the base and SP starts at zero. Set SP explicitly for
  programs that use a stack.
- `load(_:at:)` writes aligned 32-bit instructions. The address defaults to
  the base. `writeMemory(_:at:)` and `readMemory(at:count:)` work with bytes.
  Addresses are guest addresses. Writes invalidate affected cached code and
  leave PC unchanged.
- Edit `state` between calls to set PC, SP, PSTATE, the 31 X registers, or
  the 32 vector registers. `fpcr` and `fpsr` live on the interpreter. Restoring
  register state alone does not restore memory. Keep any exclusive reservation
  address, size, and generation together. A reservation must be naturally
  aligned and its size must be 1, 2, 4, 8, or 16 bytes.
- `step()` runs at most one instruction. `run(maxInstructions:)` returns
  the number retired during that call and a stop reason. A zero budget leaves
  state unchanged. Budgets count instructions. Registers stay in the native
  engine between calls until you read or edit them. A saved Swift copy of
  `state` stays independent of later runs.
- A vector transfer that crosses the RAM boundary faults before changing RAM,
  vector registers, or the base register. Unaligned exclusive accesses and
  atomic read-modify-write operations return `dataFault`. Ordinary scalar
  loads and stores may cross internal pages.

| Stop reason | Where execution resumes |
| --- | --- |
| `instructionLimit` | Call again to continue at the next instruction. |
| `halted` | HLT retires and advances PC. Clear `state.halted` to resume. |
| `supervisorCall`, `breakpoint`, `waitForEvent`, `waitForInterrupt` | PC stays at the trap. Handle it in the host and advance PC by four to skip it. |
| `instructionFetchFault`, `dataFault`, `unsupportedInstruction` | PC stays at the unexecuted instruction. Fix the address, change the code, or end the run. |

Host mistakes such as an invalid RAM range throw `InterpreterError`. The flat
CPU executes the native engine's supported instructions. It provides no ELF
loader, syscall implementation, MMU setup, virtual devices, or Swift VM fallback.
Treat it as research software and run trusted programs.
