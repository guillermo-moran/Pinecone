# Adaptive multicore scheduling

Pinecone and Pastel keep Linux in charge of guest tasks. All configured CPUs stay online. Host workers make independent decisions about how much work to do before returning control to the host.

## Full-system execution

The apps select `VCPUScheduling.applicationDefault`. Standalone machine factory clients continue to get fixed scheduling unless they request adaptive scheduling. In Xcode, add `PINECONE_ADAPTIVE_SMP=0` to the Run scheme environment to compare the previous behavior. Relaunch after changing the setting.

Each interpreter measures the fraction of host time spent executing instructions in windows of at least 50 ms. It enters sustained mode at 75% utilization, leaves below 50% and discards stale samples after a long wait. The measurement includes time spent executing guest spin loops. A busy loop cannot be distinguished from productive work by utilization alone.

- Busy secondary CPUs may execute up to 1,048,576 steps within the existing time limit. Long slices use fewer native checkpoint callbacks. Input delivery and continuous host pacing suppress this boost.
- Pinecone can increase boot batches from 40,000 to 160,000 instructions. The host's existing pending-input budget and network pump still take precedence.
- Pastel can increase its primary instruction limit from one to two million in the normal 16 ms profile. When the primary is idle and a secondary is busy it can wait for up to 4 ms before synchronizing devices. The primary timer and incoming interrupts can end this wait sooner.
- Pastel skips notifications for offline cores and untimed interrupt sleepers with no pending work. During interaction it requests an early checkpoint from in-flight workers before joining them. The host still waits for all workers before inspecting mutable guest RAM.

## Pinecone native Alpine

The separate native runtime uses a budget per execution thread at the AArch64 userspace boundary. Two complete short dispatches in one address space raise the budget from 65,536 to 131,072 instructions. Four raise it to 262,144. System calls, faults, interrupts, slow dispatches, long gaps and address-space changes clear the streak. Single stepping still executes at most one instruction. The normal kernel interrupt token and code validation remain in effect.

Build the runtime with the [native kernel instructions](native-kernel.md) before packaging it. A previously compiled runtime will keep its old behavior. The same environment switch selects the fixed 65,536-instruction budget in the updated framework.

## Repeat the comparison

From the Pinecone repository, run the scheduler tests and the native budget checks.

```sh
swift test -c release --filter 'ARM64MultiVCPUTests|ParallelVCPUClockTests|HostExecutionPacerTests'
xcrun clang++ -std=c++20 -Wall -Werror scripts/native-kernel/adaptive-dispatch-contracts.cpp -o .build/smp-contracts
.build/smp-contracts
```

From the sibling Pastel folder, run the following after other builds finish.

```sh
SMP_TRIALS=3 swift test -c release --filter SchedulingTests
```

This uses temporary copies of Raspberry Pi OS Lite in Pastel's Images directory and the Alpine full-system disk in arm64viz/artifacts/linux-shell/out. Set SMP_GUEST to Pastel or Pinecone to run a single guest. Each pair alternates order. Compare medians within each guest. The workloads check their arithmetic, time the shell's response and exercise two concurrent processes. Timings exclude disk setup and SwiftUI. A serial echo includes guest shell scheduling and UART handling. Measuring touch-to-display latency requires the app and display pipeline.

For the native iOS path, first stage a matching runtime and Alpine image as described in the [Pinecone build guide](../Apps/iOS/MobileOSHost/README.md). Build a separate benchmark app from the repository root. Replace the simulator identifier with the UDID of a booted simulator.

```sh
xcodebuild -project Apps/iOS/MobileOSHost/MobileOSHost.xcodeproj \
  -scheme MobileOSHost -configuration Release \
  -destination 'generic/platform=iOS Simulator' -derivedDataPath .build/smp-ios \
  CODE_SIGNING_ALLOWED=NO PRODUCT_BUNDLE_IDENTIFIER=me.gmoran.pinecone.smptest build
python3 scripts/native-kernel/benchmark-scheduling.py SIMULATOR_UDID \
  .build/smp-ios/Build/Products/Release-iphonesimulator/Pinecone.app
```

The script refuses an existing installation of the benchmark ID. It installs and removes its own test app on every trial. The timer starts at launch and stops when Phosh reports ready in the simulator UART log. Each trial includes first-run initialization with fresh app data. Keep the simulator in the foreground and run without concurrent builds.

## Local Release measurements

The full-system comparison ran three pairs on the same Mac. Each guest booted from a new copy. Times below are medians. The single-process and concurrent tests each sum integers in awk and check the result, using 150,000 iterations per process on Raspberry Pi OS Lite and 30,000 per process on Alpine. Compare each row across modes. The last row for each system is the median of each trial’s 12 serial echo response times.

| Guest and workload | Fixed | Adaptive | Change in elapsed time |
| --- | ---: | ---: | ---: |
| Pastel, 4 CPUs, Quick shell | 3.474 s | 3.537 s | +1.8% |
| Pastel, one process | 0.902 s | 0.673 s | −25.3% |
| Pastel, two processes | 0.828 s | 0.756 s | −8.7% |
| Pastel, serial echo | 1.61 ms | 2.39 ms | +0.78 ms |
| Pinecone, 2 CPUs, full-system shell | 2.749 s | 2.844 s | +3.5% |
| Pinecone, one process | 2.237 s | 1.869 s | −16.5% |
| Pinecone, two processes | 2.468 s | 2.707 s | +9.7% |
| Pinecone, serial echo | 12.51 ms | 11.72 ms | −0.79 ms |

These are small samples with visible variability. For example, the adaptive Alpine two-process runs ranged from 2.49 to 5.44 seconds. The measurements exclude concurrent builds. An earlier development trial during compilation timed out waiting for the concurrent Alpine processes. Guest shell times do not predict a full desktop login, Chromium startup or a physical iPhone’s input latency.

On a warmed iPhone 18 Pro simulator, four fresh native Alpine launches took 18.989 s fixed, 19.103 s adaptive, 19.310 s adaptive and 19.406 s fixed. The medians were 19.20 s fixed and 19.21 s adaptive. There was no measurable desktop startup improvement. Earlier warm-up pairs were inconsistent (38.00 s fixed then 28.11 s adaptive, followed by 20.29 s adaptive then 19.10 s fixed). The ready marker comes from Phosh and does not measure the first displayed frame.
