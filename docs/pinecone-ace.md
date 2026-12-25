# Adaptive compressed execution

Every full-system vCPU in the CLI and iOS host uses adaptive compressed execution (ACE). The native kernel runs through its own C adapter. Single-step execution, partial budgets and ineligible instructions still use scalar handlers.

Each vCPU matches decoded basic blocks against an ahead-of-time C dictionary. The planner uses dynamic programming to partition each hot block into scalar instructions and fused tokens, including partially overlapping candidates. The initial cost estimates are heuristic. Execution feedback tracks achieved dispatch reduction and delays reuse of plans with poor coverage. Selected MOVZ/MOVK sequences store the final constant in the plan. A specialized counted-loop handler batches independent increments and decrements subject to the remaining guest budget and backedge checkpoint policy.

The C dispatcher handles partial tokens and instructions with observable side effects, including memory accesses. The architectural dictionary also supports PC-relative page address construction and comparison followed by conditional branching. The latter updates NZCV and returns the guest branch destination. Generated register operations forward dependent values locally. The runtime keeps the interpreter's existing multi-block shortcuts available. The interpreter samples block entries without bypassing multi-block shortcuts.

The plan cache uses four ways per set and filters out blocks seen only once before admission. Each vCPU also has a 16 KiB table of 2,048 hints. A hint identifies a block position in a validated trace and a plan slot generation. A match can reuse an active plan or skip the search for a known scalar-only block. Warming and demoted plans still advance their admission counters. Rebuilding a trace assigns new positions. Replacing a plan advances the slot generation. Restoring a snapshot or wrapping either counter clears the hints.

Ordinary blocks and blocks inside traces use separate timing comparisons. Roughly one eligible lookup in 256 measures selection alone, including misses. A separate one in 128 samples a complete block. The fused and miss timings include selection, while the scalar reference starts after selection. Each sample executes the guest once. Plans can be demoted after eight samples per arm with matching relative exit PCs and execution paths. Partial traversals and samples over 1 ms are excluded.

## Cache and measurement

- Alpine vCPUs automatically restore and save active plans under `me.gmoran.pinecone/ACE/alpine/` in the host cache directory. If the cache directory is unavailable, the host uses temporary storage. Each CPU owns a separate `vcpuN.plans` file. Diagnostic commands use separate directories. Cache loads validate the dictionary and the stored plans, and each lookup checks the current guest instruction words. An invalid snapshot starts a cold run.
- Each vCPU retains its most recent 256 block samples in memory, taking one sample every 4,096 eligible visits. The companion `vcpuN.plans.profile` records the guest instruction words in chronological order. A partial budget, exception, or branch can affect how many of those instructions retire. The owner atomically replaces each file between slices or at shutdown, including an empty profile if a short run produced no samples. No per-block file writes are required.
- The macOS CLI accepts `PINECONE_ACE_CACHE` as a destination for isolated measurement runs in an existing writable directory. Secondary CPUs append `.vcpuN` to that filename, and profiles append `.profile`. Planning and sampling remain active for every run.
- The backend performance snapshot reports ACE block visits, planned blocks, tokens executed, guest steps fused, loop iterations, cache hits and lookups, promotions and demotions, constructions, evictions, and allocated cache bytes. A token dispatch can cover multiple guest steps. Cache memory is additional to the existing decoded-block cache.
- `hintHits` and `negativeHintHits` count reuses of active and scalar-only decisions. `lookupSamples` and `lookupNanoseconds` include the subset reported as `missSamples` and `missLookupNanoseconds`. `missBlockSamples` and `missBlockNanoseconds` measure complete blocks on the independent timing stream. These fields are optional when decoding old reports. Rebuild C clients with the updated `AVZNativeACEStatistics` layout.
- The offline ranker in `scripts/ace/rank.c` reads the recorded blocks. Its overlapping match counts give an upper bound on dispatch savings for each candidate. The runtime planner selects disjoint matches. Edit the stable token definitions in `scripts/ace/patterns.ace` and run `python3 scripts/ace/generate.py` to update the compiled vocabulary, dictionary fingerprint, and differential fixtures.

## Validation on the selected target

The regression sources in `scripts/ace` exercise generated handlers against the scalar C interpreter, partial budgets, counted-loop exits, exclusive-access callbacks, fences, faults, mutable code, planner feedback, and cache persistence. The shell runners compile and run those harnesses on their host. Use the [Alpine workload](../scripts/ace/alpine-workload.json) for full-system CLI tests with a private disk copy.

For full-system evaluation, compare dictionaries using the same guest image, startup state, CPU count, host build, and checkpoint settings. Record cold and warm plans separately. Compare end-to-end wall time and guest steps per second alongside ACE counters. Historical benchmarks below predate automatic ACE and profiling.

## Parallel interrupt delivery, December 24, 2026

The parallel CLI now parks the primary vCPU on a condition that an incoming interrupt can signal. Previously a timed sleep could delay an interrupt by up to 10 ms. A primary with no timer could also end the run while another CPU was preparing to wake it. The new wait checks the interrupt level under the same lock used by the wake callback. It honors the next timer deadline, the remaining host budget and a 10 ms limit for polling devices. A guest with all CPUs halted, offline or waiting without a wake source can still stop.

Each secondary has its own condition. The interrupt controller sends a target mask after releasing its lock. A pending line can become deliverable on enable, retargeting or end of interrupt. Reasserting a pending line preserves the event counts without repeating its wakeup. Timer interrupts no longer extend the iOS input pacing grace period. Both the primary and secondary pacing waits respect local timer deadlines.

The [paired trials](../experiments/ace/2026-12-24/vcpu-scheduling.json) alternated build order and used the updated [scalar trace executable](../experiments/ace/2026-12-24/trace-operations.json) as the previous release. The guest counter rates, checkpoint cadence and instruction limits were unchanged. Host CPU time sums user and system time for the CLI process across all threads.

| Boot milestone | Previous median | Updated median | Host CPU time, previous → updated | Runs per build |
| --- | ---: | ---: | ---: | ---: |
| Minimal Linux, two vCPUs, start of `/init` | 1,400 ms | 503.5 ms | 728 → 596 ms | 12 |

All 24 runs reached the marker without timer fast-forwarding or Swift fallback. Linux previously ranged from 619 to 1,544 ms and now ranged from 483 to 559 ms. The primary sometimes executed more than 100 WFI instructions in both builds, so the wait count alone does not predict the delay. Measurements cover this milestone on macOS arm64. Interactive performance and iPhone energy use remain unmeasured.

Run `python3 scripts/test-cli-parallel-yields.py .build/release/arm64viz` after a release build. The timer and interprocessor interrupt cases start a secondary with PSCI, park the primary without a timer, and require the secondary to send a software interrupt before the primary can halt. The test selects each worker ID from 1 through 7.

## Scalar trace execution, December 24, 2026

The interpreter recognizes four common endings when it builds a trace. These cover a compare and conditional branch with up to two intervening moves, two variants of a byte load and branch, and a relative jump through a table. The trace reuses its existing candidate byte per instruction. It stores no table contents or guest-specific addresses. Common shifted arithmetic, logical operations and bit extracts also take fewer operations in the dispatcher.

Each sequence must fit inside one basic block and the remaining instruction budget. Loads require a valid, aligned translation to RAM with no host observation. The interpreter checks this before changing any register. A miss leaves the original instructions to handle translation, callbacks and faults. ACE, compact execution and backedge checkpoints retain their own paths.

The [follow-up trials](../experiments/ace/2026-12-24/trace-operations.json) use the updated executable from the preceding [scheduler comparison](../experiments/ace/2026-12-24/interpreter.json) as the baseline. Both builds ran interleaved on macOS arm64 with the same release flags and matching Linux boot inputs. The Mach-O text segment grew by 16 KiB.

| Milestone | Previous median | Updated median | Runs per build |
| --- | ---: | ---: | ---: |
| Minimal Linux, two vCPUs, start of `/init` | 1.366 s | 1.3735 s | 12 |

Minimal Linux runs clustered around 0.6 and 1.4 seconds on both builds. These
results predate the interrupt delivery changes above.

Run `sh scripts/run-native-trace-operations.sh` and repeat with `--ubsan` to compare composed traces with single-instruction execution. The 13,872 comparisons cover partial budgets, branch decisions, checkpoints, register overlap, writeback, sign extension, translation misses, observed memory and faults.

## Full-system interpreter measurements, December 24, 2026

The parallel CLI resumes a runnable primary vCPU after a productive yield. A real wait for interrupt or a zero-step yield still uses the idle path. The native interpreter specializes the scalar trace loop at entry, using the same instruction handlers as the general loop.

Adaptive traces retrain automatically. A trace can relearn a branch after 24 consecutive exits from the same block to the same PC in its first six blocks. The predictor preserves the first edge of a cycle.

The [individual trials](../experiments/ace/2026-12-24/interpreter.json) compare release builds on macOS arm64. These early, small samples predate the larger interrupt-delivery run above.

| Milestone | Original median | Updated median | Runs per build |
| --- | ---: | ---: | ---: |
| Minimal Linux, two vCPUs, start of `/init` | 2 timeouts at 7 s | 0.981 s | 2 |

The execution harness matched the control digest across 153,239 cases, including 144,405 hardware comparisons. All 12 validation groups and 1,647 mapped boundary cases passed. The native regression scripts run independently of the guest images. Build the release CLI first and pass its path to the scheduling regression.

```sh
python3 scripts/test-cli-parallel-yields.py .build/release/arm64viz
sh scripts/run-native-dispatch-boundary-regressions.sh --ubsan
sh scripts/run-native-superblock-retraining.sh --ubsan
sh scripts/ace/run-planner.sh
sh scripts/ace/run-boundaries.sh
sh scripts/ace/run-differential.sh
```

## Phosh replay

The [dispatch matrix](../scripts/ace/dispatch/README.md) uses archived Phosh
instruction samples for training and held-out evaluation. Pair replay results
with full-system Alpine measurements when evaluating changes to the engine.
