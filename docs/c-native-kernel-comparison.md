# Comparing C execution with Kernarium

Pinecone builds its native Alpine runtime with a single C interpreter.
`scripts/native-kernel/c-engine-adapter.cpp` implements Kernarium's `CpuEngine`
boundary using Pinecone's C execution context and block cache. Kernarium supplies
the Linux kernel integration, address spaces, scheduler, signals and devices.
Prepared handlers and the fixed-register loop run whenever the block, budget,
mapping and interrupt guards permit them. Other instructions use checked C
semantics. Diagnostics collect aggregate counters automatically.

The trials below report historical measurements. The independent Kernarium
interpreter is a benchmark reference only. No build or launch setting selects it
in Pinecone.

## Cross-page linking trial (2026-11-24)

The native C engine now remembers source-page proofs for the current execution
lease. When a linked block branches to another already checked page, the C loop
can validate that page's publication version and continue without the C++
checkpoint. It still checks the mapping, interrupt, stop and signal boundary
before using a borrowed version token. A missing proof, stale publication or
two-page instruction window goes through the original checkpoint. A lease ID
keeps pointers from earlier execution leases out of the fast path. The resident
block index now includes the guest page number so equal offsets in neighboring
pages can remain resident at the same time.

Four alternating on/off pairs in the same binary took 61% less time in a
four-page branch loop and 45% less time with memory operations in that loop.
Both engines completed the same guest work. The resulting C path still took
about 10.8× Kernarium's time on the branch loop and 7.8× on the memory loop.
Broader probes were within about 1.3%, while the shortest entry probes took
up to 2.5% longer. The same-binary toggle isolates the page proof table with
the resident index fix present in both modes. Normal and UBSan suites passed,
including publication, mapping changes, expired leases, collisions, signal
boundaries, and exact retirement. Component results are under
`.build/native-cross-page`.

## Resident dispatch trial (2026-11-24)

Kernarium's resolved edge loads the destination handler and stream, charges a
block against its retirement quota, and branches directly. The C engine was
still selecting a composed trace or looking for a successor before it could
enter much of its warm compact code. The native C adapter now opts into a
bounded resident table per execution context. A validated lookup enters the
original cache-owned prepared block during entry or at a guarded same-page edge.
Misses, semantic streams and crossings that require a host checkpoint retain
the existing path. The table borrows pointers from its paired cache. Key, reset,
code epoch and live entry serial checks prevent reuse across context changes,
code publication or slot recycling. The source and interrupt guard remains at
each existing block boundary.

Four alternating on/off pairs using the same final binary and matching guest
results took 18–22% less time on short branch-heavy workloads and 13–15%
less time on native memory workloads with resident dispatch enabled. The
ordinary workload set took 6–16% less time. Kernarium remains substantially
faster on the same native memory fixtures. Normal and UBSan tests passed for
the final source, including warm dispatch, partial budget, code replacement,
interrupt exit, native alias publication and generation reuse. Component
results are in `.build/native-resident-dispatch/results-off-on.json`.

## Building and checking

Use a fresh checkout of the pinned upstream revision and rebuild after CPU
changes. See [runtime build prerequisites](native-kernel.md).

```sh
scripts/native-kernel/build-console.sh /path/to/Kernarium .build/native-kernel/c-runtime --xcode-26-compat
python3 scripts/native-kernel/test-c-engine.py --source /path/to/Kernarium --build .build/native-kernel/c-runtime
```

The qualification runner verifies the CPU identity, compares direct and factory
execution, and checks native arithmetic, FP state, interrupt delivery, selective
retirement, publication, MMU quiescence, cache ownership and allocator failures.
Only separate qualification objects include controls to compare individual
executors. The runtime archive contains no such controls. Add `--ubsan` to
recompile the C core and harnesses with undefined-behavior instrumentation in
an isolated copy of the archive. Generated files stay in
`.build/native-kernel/c-engine` unless `--work-dir` is supplied.

For differential benchmarking, `compare-c-kernarium.py` requires an independently
built reference library from the same upstream revision and native MMU interface.
Pass its build directory with `--build` and the patched headers with `--source`.
The runner rejects Pinecone CPU builds as references.

The integration patch and adapter have GPL-2.0-or-later notices; the pinned upstream
license and attribution are retained in `scripts/native-kernel/LICENSE.upstream`.

## Implemented boundary

The adapter binds GPRs, vectors, SP, PC, NZCV, FPCR/FPSR, TLS, timer reads,
SVC/BRK exits, pending interrupts, signal-return boundary hooks, TBI data addresses,
and native MMU fault metadata. A bounded per-generation LRU retains C execution/cache state across address-space
switches. Mapping changes stop execution and refresh native translations and RAM
descriptors. Native source-page stamps validate cached instructions before reuse;
changes to unrelated code do not discard the current process's warm instructions. Instruction-fetch lookahead faults
are distinguished from faults at the executing PC. EL1 control operations are
rejected at this EL0 boundary, rather than executing full-machine semantics.

The C context has optional per-instance atomic and native-FP bindings. Register
loads clear them, and the adapter reinstalls them before execution. Existing C
callers retain their previous behavior. Native FP state is seeded from the guest
and restored before returning to host code; the supported environment excludes FP
traps and AFP. The C-selected runtime advertises a conservative feature profile,
rather than all ISA features supported by Kernarium.

Atomic operations use authoritative native backing pointers. Scalar LSE operations
use host atomic operations; exclusives use the host monitor, with write authority
primed before the exclusive load and the validated backing pointer retained for
the store. This avoids value-only CAS fallback accepting ABA. Adjacent and
split-block retry loops need to remain in the qualification suite. Reservations
across arbitrary helper misses and synthetic budget boundaries are still a
qualification concern; passing a short loop does not prove all concurrent programs.

The private sparse-RAM bridge caches separately granted read and write pointers
for 4 KiB pages. A miss obtains authority from the existing native MMU; unaligned
and cross-page accesses retain the slow path. Each admitted execution run advances
its descriptor epoch, so a pointer cannot survive the native execution gate being
released. Mapping changes quiesce execution before changing backing or permissions.
Executable writes still require the existing DC/IC publication path; the bridge
does not invent an independent code-coherency mechanism. Its typed scalar helpers
remain out of line to keep memory-table temporaries out of arithmetic dispatch.

## Evidence and limits

The comparison runs identical instruction bytes, mapped backing memory and initial
register state in a real native UML address space. Samples check architectural
state, complete data-page contents, exit reason and known instruction counts.
The reference can overcount retirement on long chained loops; its raw count is
retained, while throughput uses the independently verified known work. Results,
compiler/source hashes and raw samples stay under ignored `.build/native-kernel`.

The initial prepared optimization specializes only ordinary ADD/SUB immediates.
Alternating-order measurements showed about 18.5% faster arithmetic, essentially
unchanged stores and about 4.3% slower mixed ADD/UDIV. This trial predates the production prepared stream.

A cache-preserving callback binding removes defensive C-cache checks only where
native callbacks cannot invalidate or recycle that cache. Alternating same-binary
measurements (20 warm samples per mode) improved the memory loop from 152.79 to
171.43 MIPS (12.2%); ALU and mixed workloads were essentially unchanged. Ordinary
C callers retain all checks. Ownership/invalidation tests cover both settings.

The native runtime supplies a signal-return boundary hook. The adapter previously
materialized all GPR/SIMD state at every block just to test the PC. An optional
PC-only boundary probe now filters that work. Generic boundary hooks still receive
complete state and can mutate it, including when returning an exit indication.

The integrated C adapter's synthetic throughput remains substantially below
Kernarium, particularly for memory workloads. Compare its own measurements before
attributing differences to instruction dispatch alone. Verify Alpine startup separately.

### Compact C execution

The native-kernel C adapter now opts into a private compact execution loop. Its
prepared records hold specialized operation selectors and precomputed operand
offsets; PC and NZCV stay local between instructions and are committed before
callbacks. Cold instructions use the retained C implementation, while blocks with
existing semantic accelerators retain the established loop. This adds neither a
third CPU engine nor a JIT.

Prepared block streams allocate lazily and are released on retirement,
invalidation, replacement, cache clear and destruction. Composed traces append
records to their existing lazy allocation. The public architectural CPU structure
does not contain the private RAM descriptor or prepared operands. The native-kernel adapter supplies the RAM binding.

Fault, TLS, signal-return, FP, atomic, native mapping replacement and executable
alias publication checks pass against the integrated C-selected console archive.
Production alternating warm measurements versus the preceding C build measured
1.76× ALU, 1.63× scalar memory, 2.03× mixed, 1.62× stores and 2.07× flag-heavy
throughput, with matching architectural state and known retirement. Budgets of
16/32/256 instructions improved 1.14×/1.27×/1.54×; repeated syscall returns improved
1.17×. Source and binary hashes accompany `.build/c-engine-production/results.json`.

### Native cache retention and shared code

Data mappings and code changes use separate native MMU sequences. The adapter
retains decoded instructions across data-only map/protect/unmap operations, while
still stopping at mapping checkpoints, refreshing native translations, and starting
a new sparse-RAM epoch. Executable changes are checked through native shared source-page stamps before
executing the next block. Same-identity publication changes now retire the affected
source VA pages at a safe boundary; ambiguous changes still clear the selected
generation's C cache. Other executable aliases retain their old native stamp and
must independently fail their guard before execution; publication is not assumed
to affect only the VA used by the writer.

A separate shared-page guard closes a pre-existing cross-address-space hole:
publication in one address space changes the shared backing stamp even when the
observer's local code sequence does not change. The private
`c-engine-code-stamps.hpp` tracker records identity/version around each successful
instruction fetch and validates the next block's possible two source pages.
Checkpoint interval one caps execution to one decoded block (at most 16 words),
including when a larger composed trace is cached. Changing that interval requires
redesigning this guard; it must not be treated as a free tuning parameter.

Opaque handles are reacquired before use after mapping changes. Publication during
decoding requests a bounded safe-boundary retry, rather than a synthetic guest
fault; a mismatched stamp never blesses old bytes with a new version. Tracker
capacity requests a clear without silently evicting metadata for cached code.
Continuing boundary hooks are followed by fresh mapping/interrupt and PC checks
before any borrowed handle is read.

Retained fixtures cover data-only cache/decode-count preservation, executable
mapping replacement, same- and cross-address-space aliases, a changed second
source page, publication during fetch and between blocks, tracker capacity, and
mapping changes and misaligned PCs from continuing hooks. The attempted
successor-lookup shortcut regressed short branch workloads by 13–15% and was
removed; it is not part of this implementation.


### Address-space cache ownership

The native runtime reuses a CPU engine on its carrier across guest address spaces.
The initial adapter discarded all C state on every generation switch, so switching
back to an already-running process decoded its code again.

The adapter now owns up to 32 LRU generation slots. Each keeps its native
execution context, C execution context/cache, shared-code stamps and sequence
snapshot together. Every run still reloads architectural state and resets borrowed
RAM and exclusive state. Returning to a resident generation preserves warm decode
and prepared streams. Retired numeric-generation reuse recreates execution state
and resets native TLB state before reading old handles.

Eviction reuses the cache's allocated storage with sparse clear. Allocating a fresh
large cache for every eviction caused `calloc` to touch recycled slabs and raised a
17-generation churn probe to roughly 610 MiB. Reusing storage reduced that probe
to approximately 122 MiB, stable across three additional cycles with 16 resident
slots. These measurements cover only the synthetic fixtures.

Normal and UBSan fixtures alternate two generations with different instructions at
the same VA for 1,000 rounds, checking register, vector, SP, flags, TLS and RAM
state, unchanged resident decode/reset counters, publication, exact LRU capacity,
eviction/reload and numeric-generation reuse.


### Publication policy

`DC CVAU`, like the other supported data-cache clean operations, is a coherent
backing NOP. Only `IC IVAU` publishes instruction changes. The original adapter
incorrectly published for both, creating one cache flush per cleaned cache line.

Code-sequence changes alone now acknowledge the MMU publication without clearing
unrelated instructions. Every next block still passes the native source-page guard;
branches to changed code retire stale state before executing new bytes. Mapping
changes and pending interrupts retain their stop/reentry behavior, and handles are
reacquired before use after mapping changes. The retained publication contract runs
100 unrelated DC+IC publication pairs without extra decodes or resets, observes
exactly 100 instruction publications, and then executes updated code after branching
to the affected source page. Normal, UBSan and actual-archive qualification cover
this policy along with the earlier alias and race contracts.

ThinLTO and the native block-only/no-trace experiment were rejected after sustained
workload regressions; production keeps its compiler flags and trace implementation.

### Selective source-page retirement

A source mismatch qualifies for selective retirement only when a successful
native stamp read observes a changed version with the same identity and unchanged
mapping lease. The tracker collects at most the two pages covered by one decoded
block. At a boundary before C entry or after C execution returns, the adapter
invalidates each entire 4 KiB source page in the C cache **before** forgetting its
native stamp. Every unrelated page proof remains recorded. Identity changes,
failed mapping reacquisition, missing handles, fetch races, capacity exhaustion
and unclassified failures retain the whole-cache fallback.

Native instruction fetch uses the VA as its C-cache physical source key. Sparse
invalidation retires resident and prefetched entries and changes their serials;
copied traces require those resident serials to remain valid. Other aliases are
not silently forgotten: their shared native version changes and their own guard
must reject them when visited. Checkpoint interval one and the native execution
lease remain unchanged.

The public sparse-range invalidator had a separate linked-list deletion bug:
adjacent pages can share a bucket, and retiring a cross-page entry could erase
the iterator's saved sibling link, stranding older entries. The narrow fix skips
those soon-to-be-removed sibling links before retirement. The retained public API
regression and independent native guest test fail against the old implementation
and pass the corrected implementation, including precise register prefixes.

The clean publication-churn probe runs 300 publications with 128 unrelated warmed
blocks. All three modes produce the same guest fingerprint and known retirement.
Selective retirement measures **1.62×** throughput versus both current 32-state C
and the same-binary whole-clear control, reducing decodes from **38,700 to 300**
and whole-cache resets from **300 to zero**. Broad and branch probes showed
little change. The four-pair native repeat measured page/whole ratios of
0.9979, 0.9993, 0.9802 and 0.9908. One native variant remains about 2% slower.

Normal and full four-C-object UBSan proofs cover exact guest state, partial
budgets, aliases, collision traversal, mapping/identity fallback and code
publication. Four hundred native publications preserve an unrelated decoded page;
a warmed copied-loop test confirms actual superblock execution before replacing
its source. The paired whole-clear control reproduces the lost decodes. Evidence
and source receipts are under `.build/native-page-invalidation`.

`source_mismatch` in the aggregate profile now counts fallback
whole clears. `source_page_events`/`source_pages` count successful selective
retirements separately. Publication, identity, mapping, missing, unknown and
eligible-event counters expose which failures qualify; category flags can overlap
for a two-page failure. `prepared_discarded` includes sidecars actually retired by
either policy and excludes context-owned composed buffers. New policy/diagnostic
fields follow the existing `low_`/`high_` buffers in `CEngine`, preserving its prior
hot member offsets.

### Static tail-threaded handler experiment (rejected)

An isolated C prototype replaced eligible, fully admitted native ALU/flags/branch
blocks with small precompiled handlers sharing a four-register signature and
Clang `musttail` transitions. Operand preparation was cached; memory, cold and
partial blocks retained the established C flow. Existing native source, interrupt,
budget and block-boundary guards remained in force. Disassembly confirmed genuine
per-handler indirect tail branches. A million-handler test used a bounded stack
(16-byte measured span under UBSan), rather than recursively growing the stack.

Correctness passed 1,280 full-CPU UBSan cases, the retained 2,128 core, 5,296 hot
memory, 97 admitted-stream and 13 guard cases, and native TLS/FP/atomic,
backedge/publication, generation and RX/RW alias contracts. The newest alias proof
checks selective source-page retirement, with both baseline and candidate retiring
exactly nine instructions and independent observers executing the published ADD7.

The clean gate used identical native adapter/support objects, a stopped simulator
guest, idle collaborating agents and two alternating baseline/candidate trials.
Guest fingerprints matched. Nevertheless, ALU throughput fell 6.9%, fallback
stores 5.8%, and four-block branch probes 0.8–3.9%. Native prologue/indexed-memory
variants fell 1.5–9.4%, while repeated syscall entries fell 19.7%; fixed short
instruction budgets were approximately flat. The candidate is **rejected**, with
no production changes. Sources, assembly, proof logs
and measurements are retained under `.build/native-tail-threaded`.

These results show the remaining cost of native block admission and guarded continuation.

### Rejected direct-link descriptor deduplication

A separate ignored candidate built the target metadata once for the existing
exact/recent link tables instead of repeating serial-token, property and prepared
stream getters. It preserved outgoing-hint resets and every existing lifetime,
key, serial, reset and publication guard. Native CPU/publication and edge-owner
proofs passed, including UBSan; paired guest counts and fingerprints matched.

The clean four-pair gate still failed: warm ALU was about 6.7% slower, RAM 3.6%
slower, one native variant 2.4% slower and warm short-budget-256 3.5% slower.
Isolated mixed/SVC gains did not satisfy the broad gate. No implementation change
was retained. Evidence and the rejection are
under `.build/native-link-descriptor/DECISION.md` and its raw result files.

### Owned handler-address streams

The next native-only experiment uses a separate thin executor with cached records
containing a pre-resolved host label address and copied compact operands. These
are addresses of statically compiled C handlers; no executable code is generated.
The existing decoder and semantic helpers remain authoritative. PC, NZCV and
retirement stay local across linked blocks; architectural GPR writes still go
through the existing context. The first version used a bounded pool of 64 lazy streams per context; the
source-lifetime revision below replaces that pool. Generic C callers remain unchanged;
the native C adapter uses prepared streams on every eligible block.

Each stream learns two successors. A warm edge first checks the native mapping,
interrupt, stop, signal-PC and source-page window, then cache/reset ownership,
code epochs, source/target live serials and remaining budgets. An accepted edge
continues directly at the learned target records without the normal checkpoint
call, PC lookup, key construction, descriptor copying or repeated preparation.
Every miss retains the existing checkpoint and validated lookup. Cold operations
materialize the precise PC/NZCV prefix before invoking the retained semantic
helper. A final partial block uses a bounded prefix plus budget sentinel; it
cannot be reused as a full target or add an observable outer checkpoint.

Normal and instrumented four-C-object/C++ UBSan qualification pass.
Directed qualification passes 1,562 exact-state cases covering budgets,
cross-page blocks, publication, reset, interrupt and denied loads, including
actual learned-link hits on self loops and cross-page successors. The existing
resident/linked-page guard contract also passes without extra callbacks. A real
native-MMU smoke executes 4,001 blocks with 3,991 learned direct hits and eight
full checkpoints. Counters distinguish executor entries, stream preparations,
actual warm linked blocks and retained cold semantic-helper calls.

The first clean matched trial compared both versions of the same source.
1.10–1.33× on broad probes, 1.48–1.55× on branch-heavy probes, 1.65–1.72× across
pages and 1.27–1.50× on native prologue/indexed-memory probes. Against the preceding
source, most broad probes improve 13–22% and branch probes 27–30%, but the
flags-heavy probe regresses 17%. The disabled candidate also differs from the
preceding binary, so those two comparisons must not be conflated. Kernarium
remains 2.6–6.4× faster in these probes. Ignored artifacts are under
`.build/native-hot-stream`, with comparative results maintained by the adapter
qualification harness.

### Retaining streams for the decoded source lifetime

An early cache with 64 direct-mapped slots repeatedly evicted prepared sources.

The revision attaches one immutable resolved-record blob to each live native
exact-storage decoded source. Existing retirement/refill/clear/destruction owns
its destructor; default callback-mutable C storage does not accept these blobs.
Unrelated code-epoch changes refresh edge proofs without rebuilding operands
whose decoded serial remains live. Partial final budgets use fixed context-owned
scratch plus a budget sentinel and preserve the full source records.

A learned target may already have been freed: reset and stable source/target
serial tokens are checked before the first target-sidecar dereference. Slow
checkpoint calls carry no borrowed hint into the callback, and a previous source
is used for learning only when its saved reset/serial still matches afterward.
The existing native source, signal and interrupt guards remain required.

Independent cache ownership qualification balances 32,791 allocations and
destructors, including eviction, targeted retirement, rejected installs and
teardown. Directed execution passes 1,562 cases and the existing exact-storage
guard contracts. A real native-MMU smoke retires 1.7 million instructions across
400,020 blocks with **18 stream preparations for 18 decodes**, 399,891 learned
links and 83 full checkpoints. This demonstrates removal of repeated preparation
in that workload. The decoded cache capacity bounds
ownership, with lazy record memory proportional to prepared live sources rather
than a fixed stream array per engine. Artifacts are under
`.build/native-owned-stream`.

### Linked accounting and scalar RAM hits

The prepared stream keeps continuation accounting local across warm links.
It checks the owner's static binding and CPU mode again after an observable
helper. The live mapping, interrupt, stop, signal, code version, reset and
serial checks still protect each successor before use. Scalar RAM hits use a
width-specific handler and skip materializing PC and NZCV. A miss publishes
precise state before calling the fill or fault path.

Canonical logical-immediate and bitfield operations now have prepared handlers.
Prepared scalar memory adds byte and halfword immediate and indexed forms,
and plain unscaled signed-offset forms. Sign-extending and writeback forms
retain their existing semantics path. The diagnostic and component artifacts
are under `.build/native-cheap-handlers`.

The full normal and C/C++ UBSan suites passed against the runtime source.
Four alternating component pairs with matching guest work and outputs measured
10–32% more throughput in the branch-heavy set, 20% in cross-page branching,
and 8% when that cross-page workload included memory operations. Kernarium
still delivered 5.3× the cross-page branch throughput. Broad probes ranged
from a 3% loss on fallback stores to a 12% gain on mixed work. Focused
byte/halfword immediate and indexed loops delivered 2.0–2.7× the throughput of the
constant-width RAM candidate without the narrow prepared handlers. The
prepared stream required a separate test build for that run.

### One prepared C interpreter

The native runtime built with Pinecone’s C engine prepares direct handlers for all 111 instruction
families recognized by Pinecone's decoder. The cached stream holds either
compact operands or the resolved instruction handler in the same size record.
Handlers for atomic operations, system calls and memory faults use the same
architectural semantics and host callbacks as the standalone native APIs.
Ordinary native blocks, including shorter instruction budgets, use the same
prepared stream. The fixed-register loop now handles eligible workloads.

Matched CPU fixtures retained identical guest work and results. The new stream
took 196 ms on the four-page mixed workload versus 200 ms for the previous C
stream and 48 ms for Kernarium. Pair and indexed-memory fixtures took 127–131 ms
versus 133–137 ms for the previous C stream. Kernarium took 29–30 ms on those
fixtures. Raw trials are in `.build/native-single-c/timings.json`.

The native-MMU contracts compare exact state and instruction counts across
budgets, faults, publication and interrupts. The suite verifies positive fixed-loop execution for eligible loops,
prepared handlers for system registers, and precise fallback for faulting blocks. The supported instruction set is the set already
recognized by the Pinecone decoder.

### Keep dispatch at each prepared C handler

The prepared stream uses indirect dispatch. The native runtime configures
Apple Clang to duplicate that dispatch at the handler sites. The arm64 host
object contains 82 indirect branch sites in the prepared stream, up from nine.
Conditions now use NZCV truth masks, and cached conditional control operations
prepare their mask once. Terminal branches account for the remaining block
directly. Publication, interrupt and block-lifetime checks still guard links.

Five alternating CPU comparisons kept the same input, exit and architectural
results with the prepared C engine throughout. The single-page mixed workload
took 47.55 ms versus 63.92 ms. Arithmetic with stores took 59.10 ms versus
69.22 ms, and the four pair/indexed cases took 103–106 ms versus 127–134 ms.
The four-page mixed workload took 197.34 ms versus 196.43 ms, with the matched
Kernarium reference at 47.08 ms. Changing how the two cached successor entries
were selected increased time on these tests, including the four-page loops.

### Reuse destination page proofs during C block handoffs

The short cross-page profile concentrated in the C handoff. Pinecone now
resolves the destination page proof on the first use of a link in each
callback-free execution interval. The decoded-block cache allocates the proof
epoch, so cached streams can safely outlive the execution context that first
used them. The handoff continues to check the live destination page version,
source and destination serials, mapping, interrupt and code epochs. After a
callback, the next handoff resolves the proof for the new interval. Block hit
counts and checkpoint budgets are derived when publishing the continuation.

| Four-page workload | Guest instructions | Previous Pinecone | Updated Pinecone | Kernarium |
| --- | ---: | ---: | ---: | ---: |
| Short branches | 36,000,001 | 137.83 ms | 121.60 ms | 21.23 ms |
| Short blocks with loads and stores | 68,000,001 | 194.62 ms | 175.56 ms | 48.00 ms |

The medians come from six alternating trials. Both engines used the same guest
program, mappings and loop counts. The harness checked the syscall exit, all
integer and SIMD registers, flags and the entire guest data page. Kernarium's
retirement counter returned higher counts than the verified loop work, which
sets the instruction totals in the table. A separate diagnostic run followed almost
one million C links per workload with zero generic, legacy superblock or
assembly-loop dispatches. The single-page mixed control also improved from
47.96 ms to 45.12 ms, while the store-heavy control went from 76.66 ms to
77.85 ms. The CPU samples and raw trials are under `.build/native-cross-handoff`.

### Bound the lifetime of prepared C links

A slice reuses link proofs for up to 64 handoffs. At slice entry the C
interpreter verifies the native owner and cache reset epoch. On first use of
each link it checks both block serials, the local code epoch and the destination
page proof. Each use still checks the instruction budget, mapping, interrupt,
request and stop tokens, the destination page version, and the shared cache
epoch when present. The page version catches writes through executable aliases
even when the running address space has no local publication. A callback ends
the slice. A failed live check commits the exact PC and progress at the existing
C checkpoint.

| Four-page workload | Guest instructions | Previous Pinecone | Bounded links | Kernarium |
| --- | ---: | ---: | ---: | ---: |
| Short branches | 36,000,001 | 125.26 ms | 96.91 ms | 21.47 ms |
| Short blocks with loads and stores | 68,000,001 | 175.48 ms | 148.39 ms | 48.02 ms |

Six alternating trials per Pinecone build used the same guest instructions,
mappings and loop counts as the pinned Kernarium reference. The exit, full
register state and data page matched. The single-page mixed control improved
from 45.18 ms to 40.09 ms, and the arithmetic control moved from 68.50 ms to
69.40 ms. The normal and UBSan suites passed, including a concurrent publisher
that changes the destination version or raises an interrupt while a warmed
two-page loop is running. A separate diagnostic run recorded roughly one
million linked C handoffs per workload with zero generic, legacy superblock
or experimental assembly dispatches. Raw trials and test logs are under
`.build/native-cross-slice`.

### Keep retirement state live across short branches

Sampling the same four-page branch loop put 1,319 of 1,325 main-thread
samples in or below Pinecone's prepared stream. The hottest sampled PC began
the common handoff. Its generated code repeatedly reloaded the result, spilled
the guest PC and rebuilt the retirement count. Kernarium's resolved-link tail
loads a handler and stream cursor, charges the next block, checks its slice
budget and jumps.

The prepared C interpreter now reserves the block's end count at entry and
derives the exact retired prefix at an observer or fault. PC, flags, count and
status are materialized in the checkpoint state at the boundary. Immediate
branches use a block-relative displacement prepared with their operands.
Required guard pointers are checked at slice admission. Their live values and
the destination page version are still checked at every linked handoff.

| Four-page workload | Guest instructions | Bounded baseline | Updated C | Kernarium |
| --- | ---: | ---: | ---: | ---: |
| Short branches | 36,000,001 | 95.57 ms | 78.60 ms | 21.40 ms |
| Short blocks with loads and stores | 68,000,001 | 148.55 ms | 134.99 ms | 47.70 ms |

Six alternating trials matched syscall exit, registers and the full data
page. The single-page mixed control went from 40.13 ms to 39.16 ms, and the
arithmetic control went from 69.16 ms to 68.09 ms. Deferred PC updates with
dedicated successor slots slowed the short branch loop and were dropped.
The full instruction-count audit recorded about 16 million prepared C links
in each workload and zero generic dispatches, legacy superblock dispatches,
or experimental assembly instructions. Normal and UBSan contract suites
passed. Samples, timing rows and audit output are under
`.build/native-cross-branch`.

### Resolve prepared links for the active C invocation

An installed link's borrowed destination page token now doubles as its
resolved marker. The first use checks block ownership, lifetime, code epoch
and the destination page proof. The native interpreter keeps a bounded list of the links it
resolved and clears their borrowed pointers before observers, checkpoints and
return. Renewing the execution slice still checks its owner and mapping lease.
It can reuse bindings from the same callback-free interval. Every handoff
continues to poll for interrupts and check the destination page version, so
publication through another address space revokes the link as before.

| Four-page workload | Guest instructions | Previous C | Resolved C | Kernarium |
| --- | ---: | ---: | ---: | ---: |
| Short branches | 36,000,001 | 78.09 ms | 69.64 ms | 20.99 ms |
| Short blocks with loads and stores | 68,000,001 | 134.13 ms | 121.06 ms | 47.38 ms |

Eight alternating trials matched the syscall exit, full CPU state and data
page. The single-page mixed control moved from 38.85 ms to 38.21 ms and the
arithmetic control from 67.95 ms to 67.81 ms. Larger changes to link layout
and budget tracking regressed the memory controls and were discarded.
Kernarium's resolved assembly tail does less work between blocks, including
batching more checks at its slice boundaries.

Normal and UBSan suites passed. A new 96-block ring exercises binding-list
capacity and rejects a rebound proof while the old token still matches.
Concurrent interrupt and cross-address-space publication tests also passed.
The full benchmark audit recorded zero generic, legacy superblock or
experimental assembly dispatches in both workloads. Samples, trial data,
contract logs and dispatch counters are under `.build/native-resolved-link`.

### Prepare direct successors and revoke native slices with one stamp

Immediate branches select a prepared taken or fallthrough link. A linked
handoff loads the successor handler and records without searching by guest
PC. The existing checked C dispatch learns an unresolved link and reports the
exact guest PC when a link cannot transfer. A boundary hook that redirects PC
cannot overwrite either prepared destination.

The native provider publishes a process-wide stamp before changing mappings,
raising an execution-gate interrupt, or changing a shared executable page's
version. The stamp counts overlapping publishers. C admits a bounded slice
only when the stamp is idle and the existing guards pass. C validates the
destination page before binding a link and compares the live stamp before
transfer. A changed stamp returns to the authoritative checkpoint. The CPU
still polls caller-owned request and stop words when supplied, since those
writers do not run through the native provider.

| Four-page workload | Previous C | Direct successors and revocation | Kernarium |
| --- | ---: | ---: | ---: |
| Short branches, 36,000,001 guest instructions | 69.66 ms | 63.74 ms | 21.13 ms |
| Loads and stores, 68,000,001 guest instructions | 119.73 ms | 116.07 ms | 47.33 ms |

Eight alternating trials used the same workload, mappings, guest instruction
counts, and pinned reference. Six additional trials with request and stop
words enabled improved from 75.45 to 70.16 ms for branches and from 127.72
to 122.23 ms for memory. The four pair/indexed controls improved, while the
standalone memory, store-heavy, and flags-heavy controls took roughly 4%,
7%, and 5% longer. Larger changes that specialized retirement accounting or
combined link readiness with the stamp were dropped after regressions.

Both workloads matched syscall exit, register state and guest RAM. Audits
with and without request and stop words recorded approximately 16 million
prepared C links and 252,000 revocable slices per workload, with zero
generic, assembly or legacy superblock dispatches. The normal and UBSan
suites passed, including direct-outcome and redirection cases, overlapping
publications, reserved-stamp and saturation cases, and cross-address-space
code publication. The simulator runtime framework built successfully.
Logs and timings are under `.build/native-revocable-direct`.

### Remove redundant record dispatch and preserve exact flags and stores

The branch, store-heavy and flags samples all landed in the prepared C
stream. The generated handlers advanced a second cursor before dispatch, and
ordinary stores repeatedly cleared reservation fields. Prepared records now
carry their instruction index in existing padding. The prepared C interpreter
can retire an eligible terminal ADD and B, or SUBS and B.cond, with one handler
dispatch. A prefix that ends between the pair restores the individual handler.

The flag-setting ADD/SUB handlers use the host instructions that compute NZCV
without consuming carry. ADC/SBC still consume the guest carry. They can omit
the outgoing flags when the next instruction unconditionally replaces all four
flags and no observer can run in between. An exact budget that ends at the
carry instruction still publishes its NZCV. A successful ordinary store
invalidates the reservation as soon as any observer or exit can read it. A
faulting store preserves the incoming reservation.

| Four-page workload | Previous C | Updated C | Kernarium |
| --- | ---: | ---: | ---: |
| Short branches, 36,000,001 guest instructions | 63.77 ms | 61.29 ms | 21.07 ms |
| Loads and stores, 68,000,001 guest instructions | 118.03 ms | 110.95 ms | 47.38 ms |

| Control | Before the regression | Previous C | Updated C |
| --- | ---: | ---: | ---: |
| Memory | 48.59 ms | 50.89 ms | 46.18 ms |
| Store-heavy | 68.42 ms | 73.06 ms | 63.15 ms |
| Flags-heavy | 50.95 ms | 53.50 ms | 40.22 ms |

Eight alternating trials used the same mapped programs and checked syscall
exit, registers, flags and guest RAM. Six more trials using caller-owned
request and stop words lowered the branch time from 69.88 to 67.44 ms and
memory time from 122.77 to 118.71 ms. Both four-page workloads and all three
controls had zero generic, legacy superblock or experimental assembly
dispatches. Normal and UBSan suites passed the new flag prefix and store
reservation contracts, along with the existing link and revocation contracts.
Samples, timing rows and audit logs are under `.build/native-handoff-controls`.

### Reserve the warm-link budget and reuse RAM and return proofs

The prepared C interpreter reserves instruction budget for up to 64 links using the
maximum guest block length when it opens a slice. Warm handoffs advance the
live block counter and check the same interrupt and code-publication proofs.
Near an instruction deadline, it can admit one successor using its exact
length. The interpreter publishes the exact retired prefix on exit.

The fused 32- and 64-bit immediate ADD/B and SUBS/B.cond handlers have
constant offsets for all 31 general registers. Adjacent scalar transfers of
the same width and direction can reuse a page translation when their base is
unchanged and both addresses fit in the page. C inlines the fixed-width RAM
checks. The 16-entry return-address stack checks the architectural destination
and consults a 16-slot exact-PC cache after the per-site links miss. Cached
return links borrow their proofs only until the next observer or checkpoint.

Eight alternating trials used the same programs and checked the exact guest
registers, exit PC and RAM where applicable. The Kernarium reference was
`93b26e2c51e10bbdc3281841cf634c44306688dd`.

| Workload | Guest instructions | Previous C | Updated C | Kernarium |
| --- | ---: | ---: | ---: | ---: |
| Four-page short branches | 36,000,001 | 61.43 ms | 50.99 ms | 21.16 ms |
| Four-page loads and stores | 68,000,001 | 112.69 ms | 104.33 ms | 47.45 ms |
| Four callers sharing one return site | 42,000,001 | 460.19 ms | 126.85 ms | 45.26 ms |

Six trials with caller-owned request and stop words lowered the branch time
from 67.32 to 56.26 ms and the memory time from 119.98 to 112.34 ms. The
dispatch audit recorded zero generic, legacy superblock, or assembly
dispatches in the three workloads, request variants, and memory controls.

The memory control moved from 45.56 to 44.29 ms, store-heavy from 63.20 to
43.06 ms, and flags-heavy from 40.27 to 40.24 ms. The four native pair and
indexed controls ranged from 3.2% faster to 0.9% slower. Generating fixed
offsets for standalone arithmetic caused Clang to spill live state in
unrelated handlers. Keeping the fixed offsets in the fused handlers and
inlining the current RAM lookup gave better results than the wider handler
bank and combined RAM tag experiments. Host register allocation stays with
the C compiler.

The normal and UBSan suites passed, including exact near-deadline retirement,
same-page reuse and boundary faults, five return destinations, and live code
revocation. The changed C files compiled for arm64 iOS Simulator. Trial data
and contract logs are under `.build/native-kernarium-parity`.

### Publish successor cursors and carry call continuations

A prepared successor stores its handler and instruction cursor together.
The cursor names the destination's first record. Publishing it makes the
link ready for the active lease, and clearing it revokes the borrowed
destination before an observer can change its lifetime. The live interrupt
and executable-page publication checks still run at linked handoffs.

BL and BLR put the caller's return link in the prediction stack. A matching
guest return can follow that link directly after checking the actual target.
Callbacks clear the borrowed references. Call-site metadata is revalidated
against the current cache serial, code epoch, and destination page before
it is bound again.

Dependent immediate arithmetic and stores can share a computed scalar
result. Adjacent dependent SIMD logical operations forward their vector
value while preserving both architectural results. Eligible stack epilogues
check the whole load span on one RAM page, perform the SP-relative restores
and stack adjustment, and forward X30 to the return handler. Faults and
exact budget prefixes use the individual handlers in the same C interpreter.

Eight alternating trials used the same code, mappings, instruction budgets,
and pinned Kernarium build. The fixtures checked the exit and complete guest
CPU state, as well as the data page in the cross-page workloads.

| Workload | Guest instructions | Previous C | Updated C | Kernarium |
| --- | ---: | ---: | ---: | ---: |
| Four-page short branches | 36,000,001 | 51.45 ms | 46.77 ms | 21.24 ms |
| Four-page loads and stores | 68,000,001 | 105.92 ms | 100.27 ms | 47.55 ms |
| Four callers sharing one return site | 42,000,001 | 126.64 ms | 104.14 ms | 45.44 ms |
| Stack epilogue | 24,000,001 | 56.22 ms | 50.18 ms | 12.59 ms |
| Dependent SIMD logical instructions | 12,000,001 | 66.88 ms | 29.10 ms | 7.20 ms |

With caller-owned request and stop words, six trials moved the branch time
from 57.49 to 54.46 ms and the mixed-memory time from 112.60 to 109.38 ms.
The dispatch audit recorded zero generic, legacy superblock, or assembly
dispatches in the workloads and controls.

The scalar memory control moved from 44.36 to 46.33 ms, store-heavy from
42.89 to 43.73 ms, and flags-heavy from 40.18 to 40.12 ms. The pair and
indexed controls ranged from 1.7% faster to 2.3% slower. Deferring retirement
accounting further improved the branch probes and slowed the pair and indexed
controls by about 10–16%. That variant was dropped.

Normal and UBSan suites passed, including return-link revocation, precise
faults and exact prefixes. Native SIMD hardware comparisons had zero
mismatches. The changed core compiled for arm64 iOS Simulator. Raw trials and
test logs are under `.build/native-prepared-links`.

### Keep linked-run retirement and RAM permissions in the C loop

Samples of the installed build on the matched branch and mixed-memory
programs concentrated in `avz_native_hot_stream_run`. Kernarium's short
branch samples concentrated in its linked branch and arithmetic handlers.
Pinecone now keeps one packed delta for linked blocks and retired instructions
within a bounded slice. It settles the full counters at slice boundaries,
observers and exits. A repeated in-place 64-bit ADD and branch sequence can
keep its guest register in a C local across validated edges. The live
revocation stamp and request/stop tokens still gate each next block.

The native RAM cache combines its page base and lease epoch in a tag for
each permission. It clears old entries before an epoch can repeat. Paired
transfers use width- and direction-specific handlers with the same page
checks. Adjacent 64-bit loads and stores with a common base can check both
permissions together. Each permission retains its own host pointer. If the
second permission or page check fails, the first instruction still retires
before the second can fault.

Eight alternating trials used the same workloads, exact CPU state checks, and
pinned Kernarium reference as the preceding comparison.

| Workload | Previously installed C | Updated C | Kernarium |
| --- | ---: | ---: | ---: |
| Four-page short branches | 46.58 ms | 38.50 ms | 21.32 ms |
| Four-page loads and stores | 100.22 ms | 79.27 ms | 47.26 ms |
| Four callers sharing one return site | 103.81 ms | 87.50 ms | 44.99 ms |
| Stack epilogue | 49.88 ms | 42.41 ms | 12.65 ms |
| Dependent SIMD logical instructions | 28.85 ms | 28.60 ms | 7.16 ms |

With caller-owned request/stop words, six trials moved the branch time from
53.31 to 45.28 ms and the mixed-memory time from 110.13 to 88.65 ms. Native
pair/indexed controls used 7.9–11.9% less time. The standalone scalar-memory,
flags-heavy, and store-heavy controls stayed within 1.1% of the baseline.
The audited workloads recorded zero generic, legacy superblock, or assembly
dispatches. Normal and UBSan suites passed, including live revocation during
a linked arithmetic run, exact fault prefixes with independent permissions,
and RAM lease-epoch rollover. Profiles and trial data are under
`.build/native-linked-budget`.

### Prepare SIMD logical operands and execute full-width host vectors

In the dependent SIMD probe, 1,090 of 1,503 samples in the prepared C loop
were in `avz_native_simd_logical_value`. Each fused guest pair still called
that helper twice, and the old helper selected the operation separately for
the low and high lanes. Kernarium's sample instead showed its full-width
EOR and ORR handlers, with ORR consuming the forwarded result.

The C interpreter now prepares SIMD logical register offsets and executes
the operation on a host vector in both its checked and linked loops. Pair
preparation records which operands consume the first result. One handler
covers full-width binary pairs with a dependency through the left source.
It keeps the first result in a host vector register and dispatches once per
pair. Other logical pairs use the same vector operations with the prepared
alias information. A 64-bit form still clears the upper lane, and a budget
that cuts a pair executes the precise single instruction in C.

Eight alternating trials used the previously installed C build, the updated
C build, and Kernarium `93b26e2c51e10bbdc3281841cf634c44306688dd`. Both
engines passed the expected CPU-state checks. Pinecone also matched the
expected guest retirement counts.

| Workload | Previously installed C | Updated C | Kernarium |
| --- | ---: | ---: | ---: |
| Dependent SIMD EOR/ORR | 28.52 ms | 12.31 ms | 7.26 ms |
| Four-page short branches | 38.88 ms | 37.44 ms | 21.03 ms |
| Four-page loads and stores | 81.07 ms | 77.88 ms | 47.14 ms |
| Four callers sharing one return site | 89.40 ms | 87.68 ms | 45.51 ms |
| Stack epilogue | 42.34 ms | 42.98 ms | 12.53 ms |

The SIMD probe used 57% less time and still took 1.70 times as long as
Kernarium. The new profile shows no calls to the old logical-value helper.
The sampled addresses include the full-width handler's operand and opcode
loads and the linked dispatch. The handler still selects each operation at
execution time. A wider set of specialized handlers ran
the SIMD probe at similar speed while increasing the shared-return and
epilogue times, so the single full-width handler was retained. Scalar ALU,
memory, mixed, store-heavy, and flags controls stayed within 1% of the
baseline. With caller-owned request/stop words, the branch and mixed-memory
times changed from 45.65 to 44.92 ms and 89.35 to 87.96 ms, respectively.

The dispatch audit counted 12,000,001 retired guest instructions in the SIMD
probe, including its final system call, with zero generic, legacy superblock,
or assembly dispatches. The normal and UBSan suites passed, including 6,912
SIMD pair, alias, lane-width, and budget cases. Native hardware comparisons
passed with zero mismatches, and the changed core compiled for arm64 iOS
Simulator. Profiles, trial data, and logs are under
`.build/native-prepared-simd`.

### Prepare stack restores and keep cold pair loads in C

On the identical stack workload, 2,501 of 2,506 main-thread samples in
Pinecone landed inside the linked C loop. The most frequent sampled
addresses were in the guarded handoff and at the call's update to the
return stack. Within the epilogue, Pinecone walked the original instruction
records to recompute stack offsets, interpret writeback, and identify the
load of X30. Kernarium's most sampled handlers were its linked return,
linked call, and prepared stack restores.

Preparation now records the ordered loads, their offsets relative to one
proved RAM span, and the final SP adjustment. The C handler uses one page
proof, loads the registers in guest order, and branches using the restored
X30. The aggregate linked handoff polls the live stamp and any request or
stop words before entering its bound cursor. Callers that use independent
page proofs still check those proofs at the handoff.
The linked ADD/branch loop checks the successor handler before polling so
other handlers use the regular handoff's poll. A compatible successor
still passes the live check before the loop reads its records.

On a fresh RAM lease, a same-page 64-bit load pair publishes its exact
pre-instruction state, asks for read permission, and completes in the
prepared C handler when the host grants the page. The C interpreter still
retires an exact prefix if an instruction budget cuts a fused group or a
stack access faults.

Eight alternating trials used the same fixtures and pinned Kernarium build
as the SIMD comparison. Both engines passed the expected CPU-state checks,
and Pinecone matched the expected retirement counts.

| Workload | Previous C | Updated C | Kernarium |
| --- | ---: | ---: | ---: |
| Stack epilogue | 42.02 ms | 35.24 ms | 12.26 ms |
| Dependent SIMD EOR/ORR | 12.17 ms | 11.75 ms | 7.01 ms |
| Four-page short branches | 36.80 ms | 38.19 ms | 20.82 ms |
| Four-page loads and stores | 77.42 ms | 75.99 ms | 47.44 ms |
| Four callers sharing one return site | 85.38 ms | 83.10 ms | 44.31 ms |

The epilogue took 16% less time and still took 2.87 times as long as
Kernarium. The updated sample still puts the hottest addresses at compiler
stack reloads in the guarded block handoff. Short branches took 3.8% longer
in the final no-request cohort.
With caller-owned request and stop words, the branch and mixed-memory
times moved from 44.52 to 45.58 ms and 86.90 to 83.69 ms. The broad ALU,
scalar memory, mixed and flags probes stayed within 0.4% of baseline, the
store-heavy control improved 2.2%, and native pair and indexed controls
improved by 1.4–3.3%.

The stack and SIMD probes recorded zero generic, legacy superblock, or
assembly dispatches. Each used the system-call handler once to terminate.
Normal and UBSan suites passed, including cold refill, permission denial,
negative writeback, repeated X30 restores, exact prefixes, and live code
revocation. Hardware SIMD comparisons had zero mismatches. The changed
core compiled for arm64 iOS Simulator. Trial data and profiles are under
`.build/native-epilogue`.

### Keep the call and return handoffs in the prepared C handlers

The stack profile showed native register spills around the shared guarded
handoff. The software return predictor also updated the full ring on each
call and each matching return in the call-heavy probes.

The C loop now keeps the newest continuation in one pending slot. A
matching RET compares its architectural target, consumes that slot, and
follows the prepared link. A nested call saves the previous continuation
in the return ring. Before an observer, the pending PC is saved and all
borrowed links are revoked. A return with a changed guest target still uses
that target.

Calls and returns with an already bound destination enter the next handler
directly after checking the slice budget and live revocation stamp. Slices
with caller request or stop words retain the regular polling checks. A
prepared SP adjustment and BL can also share a handler. An instruction
budget ending between the two still executes the adjustment by itself.

Eight alternating trials used the previous C artifact and the same pinned
Kernarium build. The fixtures checked exact guest CPU and RAM state where
applicable. Pinecone matched the expected retirement counts.

| Workload | Previous C | Updated C | Kernarium |
| --- | ---: | ---: | ---: |
| Stack epilogue | 35.39 ms | 25.66 ms | 12.20 ms |
| Four callers sharing one return site | 83.64 ms | 59.13 ms | 44.54 ms |
| Dependent SIMD EOR/ORR | 11.69 ms | 11.65 ms | 6.85 ms |
| Four-page short branches | 37.80 ms | 37.38 ms | 21.06 ms |
| Four-page loads and stores | 76.02 ms | 77.82 ms | 47.23 ms |

The stack and shared-return probes used 27% and 29% less time, respectively.
They took 2.10 and 1.33 times as long as Kernarium. With request/stop words
installed, short branches moved from 45.58 to 46.03 ms and mixed memory
from 83.93 to 85.89 ms. The dispatch audit recorded zero generic, legacy
superblock, or assembly dispatches. Stack, return, and SIMD each used the
terminal system-call handler once.

In a fresh eight-trial control run, the flags-heavy probe moved from 39.32
to 41.34 ms, following 39.29 to 45.12 ms in the first cohort. The four
native pair and indexed controls took 1.9–6.6% longer on the repeat. The
standalone ALU, scalar-memory, and store-heavy controls stayed within 0.5%.

Normal and UBSan suites passed, including nested BL and BLR, cold memory
callbacks, changed return targets, exact instruction prefixes, and live
revocation. Native hardware SIMD checks had zero mismatches. The C core
compiled for arm64 iOS Simulator. Profiles and trial data are under
`.build/native-handoff-live`.

### Reuse invariant vector results across a guarded backedge

A prepared full-width logical pair can reuse its results across a
countdown self-loop when neither output changes an input. The handler
polls the live revocation stamp and optional request/stop words before
each additional guest iteration. It publishes the exact counter and
NZCV at exit. Short budgets still use the individual C handlers.

In eight alternating trials, SIMD took 3.71 ms against the previous
11.47 ms and Kernarium's 6.77 ms. The audit counted 12,000,001 guest
instructions, zero generic dispatches, and one terminal system call.
The same run measured stack at 26.31 vs 12.20 ms, branches at 36.79 vs
20.74 ms, mixed memory at 76.86 vs 46.89 ms, and shared returns at
59.69 vs 44.34 ms. Raw trials are under `.build/native-parity`.

Two branch experiments were dropped after matched state-checked trials.
Extending the in-place ADD chain through a conditional terminal raised
the short-branch time from 37.23 to 53.88 ms. Caching the successor register
in the bound edge lowered it from 37.05 to 36.10 ms, with stack time rising
from 26.39 to 27.51 ms and mixed memory from 76.75 to 78.17 ms. Neither
experiment changed the retained interpreter.

### Combine arithmetic with a same-page load and store

An immediate ADD that leaves the address base unchanged can share a
prepared handler with a 64-bit load and store. The handler checks both
RAM permissions, executes the ADD first, and can follow a trailing direct
branch from the same handler. Budget prefixes and denied page access
preserve the original instruction order and fault state.

Eight alternating trials lowered mixed memory from 76.70 to 67.40 ms
(Kernarium 46.72 ms) and short branches from 36.81 to 35.23 ms
(Kernarium 20.84 ms). SIMD stayed at 3.61 ms, ahead of Kernarium's
6.94 ms. Stack moved from 26.32 to 26.56 ms and shared returns from
60.09 to 62.05 ms. Matched CPU-state and RAM checks passed. The mixed
probe retired 68,000,001 instructions with zero generic or fixed
dispatches and one terminal system call. The prefix and fault contract
also passed. Raw results are under `.build/native-parity`.

### Keep the ADD-chain exit on the warm handoff

When the linked ADD chain reaches a different handler, it publishes its
live guest register and uses the existing local warm handoff. That
handoff checks the slice budget and revocation stamp before entering an
already bound target. Slices with caller request or stop words take the
regular polling path.

Eight alternating trials measured 31.75 ms for short branches, down
from 35.30 ms (Kernarium 20.90 ms). Shared returns went from 61.67 to
59.68 ms, stack from 26.67 to 26.20 ms, and SIMD from 3.74 to 3.68 ms.
Mixed memory went from 66.80 to 68.70 ms. With caller request/stop words,
short branches went from 42.75 to 44.25 ms and mixed memory from 82.87
to 82.01 ms. The dispatch audit found no generic, legacy superblock, or
assembly dispatches in the timed probes.

Unrolling the stack restore loop, inlining the epilogue return lookup,
and caching the stack RAM page gave no consistent gain on the stack
probe. Those experiments remain out of the interpreter.

The updated branch sample still shows hot addresses at the load of the
chain-handler identity and the slice-budget comparison. The sample and
its mapped instructions are under `.build/native-parity`.

### Carry the prepared ADD operand on the bound link

An unconditional in-place ADD chain now carries the destination register
and full immediate on its bound successor. The hot loop checks register
compatibility without fetching the handler identity or the destination
instruction record. It polls revocation before consuming the successor.
Zero immediates, the maximum shifted immediate, and register changes
between consecutive blocks passed the linked execution contract.

Eight alternating trials lowered short cross-page branches from 31.65
to 28.62 ms (Kernarium 20.95 ms). Mixed memory was 69.70 ms versus
69.61 ms before, and SIMD stayed at 3.72 ms. Stack moved from 26.36 to
26.65 ms, and shared returns from 60.65 to 62.14 ms. With request and
stop words, short branches moved from 44.58 to 44.23 ms and mixed memory
from 82.56 to 84.82 ms. Raw data are under `.build/native-parity`.

### Reuse the mixed-memory page proof across compatible blocks

The linked C handler keeps the live ADD result and the independently
authorized read and write pointers across a bounded slice. A prepared
signature on the bound link identifies matching operands. Every hop
checks the live revocation stamp and optional request or stop words.
When operands differ, the handler publishes the counter and enters the
successor with its own operands and RAM checks.

Eight alternating trials lowered mixed memory from 71.48 to 56.47 ms
(Kernarium 46.76 ms). With request and stop words, the time fell from
85.76 to 70.25 ms (Kernarium 47.72 ms). Short branches took 28.71 ms,
shared returns 58.14 ms, stack 29.55 ms, and SIMD 4.37 ms. The SIMD
control took 0.21 ms longer than the paired C baseline and remained
ahead of Kernarium. Exact-state and dispatch audits passed, along with
the linked address and register change contract. Raw data are under
`.build/native-parity`.

### Keep the last load result live and combine ADD with RET

The mixed-memory chain performs every guest load and keeps its latest
value in a local. It publishes both guest registers before a handoff or
revocation exit. An ADD followed by RET now uses one prepared handler,
with the return target read after the ADD. The contracts cover aliased
loads and stores, redirected X30, and every budget prefix of the return.

In the final eight-trial cohort, shared returns fell from 64.78 to
60.60 ms (Kernarium 48.70 ms) and mixed memory fell from 59.31 to
57.85 ms (Kernarium 48.22 ms). Short branches moved from 29.90 to
29.86 ms, stack from 28.09 to 27.65 ms, and SIMD from 4.09 to 4.14 ms.
The store-heavy control rose from 42.44 to 44.03 ms. The independent
focused cohort also found lower return and mixed-memory times. All
timing cohorts matched their guest-state checks. Raw data are under
`.build/native-parity`.

The updated return profile still samples the pending-link loads and
host stack reloads around BL and RET. Kernarium's corresponding samples
are concentrated in its linked call and cached X30 return handlers.
The paired samples and mapped C instructions are in the same directory.

### Enter and return from a bound ADD/RET leaf in the call handler

A direct call to a bound two-instruction ADD/RET leaf can execute the
ADD and use the original caller's continuation when the ADD leaves X30
unchanged and RET reads X30. The handler writes the architectural link
register first, reserves room for both transitions, and polls the live
stamp before each one. Other calls use the ordinary C return predictor.
The latest pending link lives in a local and is saved to the ring before
an observer. Prepared stack-adjusting calls skip the leaf lookup.

Eight alternating trials lowered shared returns from 55.08 to 42.23 ms,
ahead of Kernarium's 44.43 ms. Short branches took 27.36 vs 20.92 ms,
mixed memory 56.16 vs 46.92 ms, stack 24.04 vs 12.24 ms, and SIMD 3.56
vs 6.98 ms. The request/stop short-branch control regressed from 45.16
to 56.85 ms. The state and dispatch audits passed. The leaf contract
exercises reading X30 inside a bound callee, and the redirected return
contract covers an ADD that changes X30. Raw data are under
`.build/native-parity`.

### Keep the temporary stack adjustment inside a bound frame call

A bound stack-adjusting call can restore an FP/LR pair and an optional
third register while keeping its intermediate SP in a local. The C
handler uses a proved RAM page and clears its cached page at observers.
It publishes the restored state and uses the caller's continuation only
when the loaded LR matches. Both edges retain their live revocation
checks.

Eight alternating trials lowered stack epilogues from 24.05 to 20.56 ms
(Kernarium 12.19 ms). Shared returns improved from 42.30 to 41.31 ms
(Kernarium 44.51 ms). Short branches moved from 27.13 to 27.24 ms,
mixed memory from 56.06 to 57.85 ms, and SIMD from 3.69 to 3.70 ms.
The same run passed exact-state and dispatch audits. The targeted frame
contract passed for both two and three restores. Raw data are under
`.build/native-parity`.

The post-change stack sample still hits the shared slice-budget compare
and a host stack reload immediately before an indirect dispatch. The
mapped instructions are in `profile-frame-disassembly.txt` beside the
raw profile.

### Execute a validated frame cycle inside the C handler

When a frame restores the original SP and its counter-and-branch
continuation leads back to the same bound caller, the C handler reuses
the proved stack page and avoids redispatching the three blocks. It
still performs every guest RAM load and polls revocation on each edge.
It publishes the appropriate state when the restored LR, branch
outcome, lease, or remaining budget ends the cycle.

Eight alternating trials lowered stack time from 20.40 to 10.55 ms,
ahead of Kernarium's 12.17 ms. SIMD was 3.71 vs 6.91 ms and shared
returns 43.34 vs 44.35 ms. Short branches regressed from 27.07 to
28.20 ms (Kernarium 20.79 ms). Mixed memory regressed from 58.33 to
60.90 ms (Kernarium 46.91 ms). With request/stop words, short branches
and mixed memory rose to 45.02 and 72.39 ms. The audit recorded zero
generic, legacy superblock, or assembly dispatches. Exact prefixes
passed at all boundaries of the two- and three-register frame cycles.
Raw data are under `.build/native-parity`.

### Keep the bound ADD countdown cycle in C

The ADD chain recognizes a bound cycle ending in an in-place SUBS
and B.NE. It carries the ADD result and counter inside the slice,
polls each guest edge, and publishes the register and exact NZCV on
exit. The contract checks differing immediates, flags, and every prefix
at budget exhaustion.

Eight matched trials lowered short branches from 27.91 to 10.81 ms
(Kernarium 20.65 ms). Stack was 11.04 vs 12.11 ms, shared returns
41.33 vs 43.89 ms, and SIMD 3.66 vs 6.76 ms. Mixed memory improved
from 59.86 to 57.22 ms and remained above Kernarium's 46.29 ms.
The default dispatch audit recorded zero generic, legacy superblock,
or assembly dispatches. Artifacts are under `.build/native-parity`.

### Keep the bound mixed-memory countdown cycle in C

The mixed-memory loop can consume a conditional terminal with matching
ADD, load, and store operands. The terminal has a distinct signature so
the ordinary four-instruction chain cannot consume it. The countdown
register must be independent of the address base and transfer registers.
The cycle executes each atomic RAM transfer in order and polls live
revocation on every edge. It publishes the exact prefix on exit.

Eight alternating trials against Kernarium
`93b26e2c51e10bbdc3281841cf634c44306688dd` measured these medians.

| Workload | Previous C | Updated C | Kernarium |
| --- | ---: | ---: | ---: |
| Mixed cross-page memory | 58.51 ms | 15.66 ms | 46.87 ms |
| Short cross-page branches | 10.90 ms | 10.81 ms | 20.83 ms |
| Stack epilogue | 11.47 ms | 11.40 ms | 12.76 ms |
| Shared return site | 42.82 ms | 42.26 ms | 44.75 ms |
| SIMD EOR/ORR | 3.89 ms | 3.81 ms | 7.29 ms |

Both cores passed the expected state checks. The dispatch audit recorded
zero generic, legacy superblock, or assembly dispatches. The mixed
contract passed with aliased RAM transfers and all 17 budget prefixes.
The request/stop controls were 45.09 vs 20.88 ms for short branches
and 70.23 vs 46.92 ms for mixed memory. These controls exercise the
regular request and stop polling path.

A fresh eight-trial repeat also beat the reference on all five probes.
The C and reference medians respectively were 16.74 and 49.19 ms for
mixed memory, 11.50 and 22.01 ms for short branches, 11.34 and 12.62 ms
for the stack epilogue, 43.20 and 45.26 ms for shared returns, and 3.95
and 7.46 ms for SIMD. All five probes reported the expected C retirement
counts and only their terminal system call used an instruction callback.

The normal C suite, UBSan suite, hardware SIMD comparisons, and arm64
iOS Simulator compile passed. Timings and audits are in
`.build/native-parity/pf-*.log` and
`.build/native-parity/*-parityfinal-audit.log`.
