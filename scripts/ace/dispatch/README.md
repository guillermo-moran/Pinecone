# ACE dispatch and compiler comparisons

Run `python3 scripts/ace/dispatch/matrix.py /tmp/ace-dispatch-results` on a host with Clang, Clang++, llvm-objdump, llvm-profdata, and the platform size utility. Each invocation requires a new output directory. The default experiment trains with the archived Phosh Settings hot-PC samples and evaluates against the unlock samples. The importer weights identical instruction windows by their highest recorded sample count. It draws a deterministic sequence of two-op register tokens with the same operands in every variant. These samples represent four common forms (ADDI+ADDI, ADDI+ADD, ADD+ADD, and MOV+MOV). They measure host dispatch and operand handling within this subset. Full-system execution also pays translation, planning, device, and checkpoint costs.

The production dictionary control reuses its predecoded tokens and operands. The other runners use the compact experiment pair layout. The matrix compares switch, computed goto, Clang musttail, C++ template specialization, and (on AArch64) assembly with and without forwarding of the first result. All runners receive a fixed token budget and store architectural registers on return. The assembly uses caller-saved registers, preserves x18 and the stack pointer, and handles mixed 32/64-bit widths and aliases. Clang variants using preserve_none require a successful probe. The script stores host and, on macOS, arm64 iOS target disassembly for the indirect musttail probe. An unavailable attribute or missing indirect tail branch excludes that variant for that target.

For each host variant, the script builds O2, O3, O3 with LTO, and O3 with PGO. It checks the complete register file against the C dictionary before timing and compares final digests across builds. Each trial shuffles variant order. The JSON output includes compiler identity, flags, target, input hashes, code section sizes, elapsed nanoseconds, guest steps, trial order and final digest. `--rounds` and `--repeats` set the measurement duration. `--train` and `--eval` accept separate files of eligible raw instruction pairs. One pair occupies each line, written as two hex words. Hardware branch events can be collected separately where host counters are available, for example with `perf stat -e branches,branch-misses -- BINARY eval.words 200` on Linux.

# Full-system PGO

Use `toolchain.py build cli|ios|simulator O2|O3|LTO|train|PGO OUTPUT` to build the full-system interpreter. Device builds accept `--team TEAM_ID`. Each build freezes a source snapshot and sets the C flags directly on its Swift package target. It records the invocation, compiler identity, build log, and effective native compiler arguments under OUTPUT. The build fails if the flags do not match the requested configuration. The app's ordinary Release configuration does not enable profile capture.

1. Make a training build, for example `python3 scripts/ace/dispatch/toolchain.py build cli train /tmp/ace-training`. The command prints the CLI path. Launch this CLI with `LLVM_PROFILE_FILE=/absolute/writable/directory/boot-%p.profraw`. Capture representative guest boot, GUI interaction and command-line runs with distinct input states.
2. For iOS training, build the `ios train` variant, install the resulting signed app and perform each training workload. Background the app to save its current instrumentation data. Copy the files from **Pinecone → ACEProfiles** in Files or export the app's Documents directory using Xcode. Closing and relaunching creates a new per-process profile. Backgrounding the same session replaces its earlier cumulative snapshot.
3. Run `python3 scripts/ace/dispatch/toolchain.py merge /tmp/guest.profdata /absolute/training/*.profraw` with the same LLVM toolchain that produced the raw profiles. Keep profiles from different source revisions and target architectures separate.
4. Build the same target again with `PGO OUTPUT --profile /tmp/guest.profdata`. Evaluate held-out workloads with the PGO and ordinary O3 builds using identical guest image, vCPU and scheduling settings. Retain each build log to check the effective C flags, including flags supplied by the host project or package manifest. Separate instrumented training times from evaluation times.

# Initial Apple Silicon replay measurement

On macOS 26.7.3 arm64 with Apple Clang 21.0.0 (clang-2100.4.1.1), the four-opportunity corpus retired 1,310,720 guest instructions per trial. Each entry below is a median of five shuffled trials in ns per guest instruction. All 32 combinations agreed on the final digest. Both calling conventions generated an indirect tail branch for the arm64 iOS device target.

| Dispatch | O2 | O3 | O3 + LTO | O3 + PGO |
|---|---:|---:|---:|---:|
| dictionary | 1.710 | 1.672 | 1.666 | 1.248 |
| switch | 1.121 | 1.133 | 1.128 | 1.073 |
| goto | 1.685 | 1.405 | 1.427 | 1.421 |
| tail | 1.329 | 1.389 | 1.372 | 1.303 |
| tail-preserve-none | 1.354 | 1.344 | 1.369 | 1.617 |
| cpp | 1.111 | 1.105 | 1.094 | 1.048 |
| asm | 1.478 | 1.643 | 1.456 | 1.433 |
| asm-forward | 1.923 | 1.972 | 1.730 | 1.744 |

Training corpus SHA-256: `764269c327388e0237c67cb38436e816b449ed08d3a39e4ce0852bec6dc38b5c`. Evaluation corpus SHA-256: `4456b9c49114d7db37912344d506b6b4d0e3f71b2d112dbd8a2f2cfe0f307ba3`. The measurements cover register pairs sampled from the archived Phosh windows. The production dictionary handles additional instruction shapes and uses its production operand layout.

To compare two CLI compiler builds through the Alpine shell prompt, use
`python3 scripts/ace/compare_builds.py CONTROL_CLI CANDIDATE_CLI --workloads scripts/ace/alpine-workload.json --output /tmp/ace-pgo-comparison`.
Both builds run ACE with a cold plan cache. The runner alternates build order,
clones the guest disks for each run and requires the same UART stop reason.
