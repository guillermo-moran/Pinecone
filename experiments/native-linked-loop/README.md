# Fixed-register linked-block experiment

Build on arm64 macOS with:

```sh
mkdir -p .build/native-fixed-register
clang -O3 -Wall -Wextra -Werror experiments/native-linked-loop/{probe.c,loop.S} -o .build/native-fixed-register/probe
.build/native-fixed-register/probe
```

The four page-spaced descriptors represent the branch-only cross-page benchmark's
ADD/B and ADD/SUBS/B.NE sequences. The loop keeps retirement, guest registers and
NZCV in host registers and dispatches to precompiled handlers. It checks the
interrupt token before touching the source-version pointer. The caller owns
descriptor and token storage for the entire call. A rejected block returns its
descriptor with the executed prefix committed. The harness stops before SVC.

The assertions check exact state after 13.5 million instructions, a stale code
version, an interrupt sequence mismatch, and a budget ending before a block.
This harness has no runtime cache eviction, mapping or signal-boundary machinery.
The same workload through the normal runtime still provides the integration gate.

## Runtime integration

These experiments enabled the prepared stream and fixed-register loop together.
The current native C runtime uses the prepared stream and fixed-register
loop automatically when the code and CPU state meet the eligibility checks.
The prepared C stream admits a bounded cycle of cache-managed blocks, checks
ownership and source-page proofs, and supplies pinned descriptors to the
assembly loop. The loop rechecks live tokens at block boundaries and returns
the exact guest PC, flags and retired prefix to the C executor.

In four alternating trials on the actual native-MMU cross-page workload,
the earlier C runtime took 43.70 ms and the integrated fixed-register loop
took 19.56 ms. Kernarium took 8.40 ms. The memory control took 77.08 ms on the
earlier build and 76.07 ms with the experiment enabled. The new binary with
the experiment disabled took 52.36 ms on the branch workload, so the
43.70 ms frozen baseline is the performance reference. All 96 native-MMU
budget, fault, fallback and publication cases passed. Raw runs are in
`.build/native-runtime-fallback/trusted-timings.json`.

Admission currently needs a reachable cycle of up to eight eligible cached
blocks. Each block handles 64-bit immediate arithmetic and ends in a direct
branch or B.NE. The runtime exposes execution totals. More detailed admission
counters would distinguish unsupported operations, missing source proofs, and
incomplete cycles.

The normal and C/C++ UBSan test suites passed with both flags set. The
fixed-loop contract compares on/off guest fingerprints and requires positive
assembly execution on the eligible native-MMU workload.

## Expanded integer and branch coverage

The fixed loop now also handles 32-bit immediate arithmetic, B.EQ and
32-bit and 64-bit CBZ/CBNZ. The normal runtime suite passed 144 real-MMU
cases, including positive activation for the added CBNZ cases.

Six alternating cross-page trials measured 18.87 ms on the branch workload,
versus 19.12 ms on the preceding fixed loop, 43.22 ms on the earlier C
runtime, and 8.13 ms on Kernarium. The expanded runtime's memory control
was 74.51 ms, versus 74.54 ms on the preceding fixed loop. Timings are in
`.build/native-runtime-fallback/expanded-timings.json`.

## Matched CPU workloads and Kernarium’s hot path

The comparison used the same ARM64 instruction streams and native guest
mappings on the same Mac. The four-page loops ran 4 million iterations with
matching exit and guest state checks. The broader loops ran 2.5 million
iterations with matching retired work and state fingerprints. These are median
elapsed times from six alternating trials. The reference is Kernarium’s
gadgets engine at `93b26e2c51e10bbdc3281841cf634c44306688dd`, using the same
local release archive and native-MMU provider as Pinecone. The archive hash
is recorded in `.build/native-lease-guard/provider-receipt.json`.

| Workload | Previous Pinecone | Shared dispatch and width-specific handlers | Handler-local dispatch | Kernarium |
| --- | ---: | ---: | ---: | ---: |
| Four-page branch loop | 50.57 ms | 50.47 ms | 50.90 ms | 20.86 ms |
| Four-page mixed load/store loop | 198.25 ms | 153.37 ms | 96.65 ms | 47.07 ms |
| Single-page arithmetic and stores | 74.77 ms | 75.60 ms | 41.42 ms | |
| Single-page store-heavy loop | 85.69 ms | 74.27 ms | 54.02 ms | |

The final mixed loop spent 1,699,648 of 1,700,001 guest instructions in
assembly in a separate counter run. The updated interpreter cut elapsed time
by 51% on that fixture and still took 2.05× as long as Kernarium. The branch-only
loop, which already used fused handlers, took 2.44× as long. Raw timings and
samples are under `.build/native-mixed-ram`.

- **Dispatch.** Kernarium prepares direct handler addresses. Host samples of the
  earlier Pinecone fixed loop highlighted its per-instruction budget check and
  dependent handler lookup. Resolving handlers in private records and
  precharging retirement per block removed both from the per-instruction
  flow. A second sample highlighted the shared next-handler dispatch and block
  entry. Keeping the dispatch jump in each handler removes the shared hops and
  gives those indirect branches separate predictor sites. The four-page mixed
  loop took 37% less time than with shared dispatch. A RAM miss rolls back the
  unexecuted suffix and resumes at the same prepared C record.
- **Warm links.** Kernarium’s resolved link reads the next entry and stream in
  one load pair, updates retirement, checks the 4,096-instruction slice budget
  and jumps. It prepares or validates mappings and code at bounded slice
  boundaries and observes guest code synchronization. Pinecone still checks
  live mapping, interrupt, code, reset, ownership and page-version state on
  each edge. Its links borrow cache-owned records, so reducing those checks
  requires a lifetime and invalidation rule for the whole slice.
- **RAM hits.** Kernarium’s width- and access-specific handlers use a packed
  software TLB entry with a guest-page tag and host-address bias. A successful
  cold refill can resume in the same handler. Pinecone’s RAM hits still check
  alignment, the cached page epoch and the backing pointer. Moving immediate
  width and access selection to preparation recovered the single-page memory
  regression. Register-offset forms share a handler, and misses remain in C.

The 393-case fixed-loop contract compares the default path to the C-only
control. It includes a warm loop that stores to RAM, crosses into an unmapped
page on a subsequent load, and checks the fault PC, retired count, register
state and committed store.
