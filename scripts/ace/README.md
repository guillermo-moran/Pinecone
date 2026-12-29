The original 64 entries draw on archived Phosh hot-PC snapshots in
`experiments/graphics-responsiveness/2026-10-29-baseline`. Each snapshot records
a bounded sample count and up to four instruction words starting at a basic
block entry. A sampled score in `patterns.ace` is the number of matching
windows weighted by their sample counts and by the dispatches saved per
match. Adjacent windows can overlap. These scores estimate opportunities,
not actual retirements, speedups or independent samples.

To reproduce the scores after choosing a test target, compile the offline tool
and run the following from the project root. Keep each capture series together
so repeated snapshots contribute only their maximum observed counter at each
vCPU and PC for identical bytes.

```sh
cc -std=c11 -O2 scripts/ace/rank.c -o /tmp/ace-rank
base=experiments/graphics-responsiveness/2026-10-29-baseline
for series in settings-hot unlock-hot loader-settings shadow-settings; do
    python3 scripts/ace/profile_input.py "$base"/"$series"-*.json
done > /tmp/ace-words.txt
/tmp/ace-rank < /tmp/ace-words.txt
/tmp/ace-rank --suggest < /tmp/ace-words.txt
/tmp/ace-rank --plan < /tmp/ace-words.txt
```

For new workloads, pass the bounded per-vCPU .plans.profile files to the same ranker. Its
default report counts guarded matches for each compiled token. The
`--suggest` mode mines two- to four-instruction sequences of supported
operations, ranks missing patterns and emits candidate DSL lines. Compare
candidates against the handler count budget and update the chosen definitions
in `patterns.ace`. Run `python3 scripts/ace/generate.py` to regenerate handlers,
dictionary version and differential inputs together. The generated handler file
lives in the Pinecone64 submodule. Commit and publish changes there before
updating the submodule pointer alongside the manifest and fixtures in Pinecone.
The generator accepts
only predefined register operations and constant folds. Support for a new guest
operation requires an exact decoder guard, width and effect semantics, and a
fixture encoding.

## Raspberry Pi OS expansion

IDs 65–84 extend the shared dictionary. IDs 1–64 retain their original
operations, operand guards and costs. The new fingerprint invalidates older
plan caches, which rebuild on demand. The generator indexes the first two
operations of each pattern in ascending ID order. The planner checks the
remaining operations and guards before comparing suffix costs.

Pastel ran four emulated cores on Raspberry Pi OS arm64 Trixie. A temporary
capture build kept each sampled block from the hot-PC sampler (one in 4,096
visits per core, up to 16 words) before the bounded profile buffer wrapped.
Lite booted to the quick shell and ran Python with math and JSON imports and
a sum of squares over 180,000 integers. The desktop image booted to the X11
panel and launched Chromium through Pastel until a window was visible.

For each capture, run `ace-rank --plan` on the same input before and after
regeneration and sum column three. This mode uses the native planner at
initial costs, so overlapping matches compete. It accepts one block of up to
16 instructions per line and honors the same optional decimal weight as the
ranker. The table reports modeled dispatches saved relative to scalar
execution. It excludes runtime admission, timing feedback and early exits.

| Capture | Sampled blocks | 64 tokens | 84 tokens |
| --- | ---: | ---: | ---: |
| Lite boot | 8,302 | 3,429 | 3,909 |
| Python | 10,022 | 5,077 | 5,687 |
| Desktop startup | 161,633 | 66,185 | 71,117 |
| Chromium launch | 386,959 | 163,363 | 172,397 |
| Archived Phosh series above | weighted | 2,188,450 | 2,188,450 |

Eight alternating pairs of optimized macOS runs used fresh Lite cards,
booted to the quick shell and summed squares of 200,000 integers in Python
without the capture instrumentation. Median accumulated plan construction
time across the cores fell from 58.3 to 23.5 ms. Median wall time was
7.00 s before and 7.04 s after. These runs establish no overall speedup.

## DietPi package workloads

IDs 85–93 extend the 84-token dictionary. The first eight additions are
register sequences. The last combines MUL, CMP register and B.cond. The
ranker's automatic suggestions exclude branches, so this last pattern came
from inspecting recurring block endings. The generator allows this specific
form and records its flag and control-flow effects in the manifest.

The training run used four emulated cores in Pastel's DietPi Trixie Quick
shell. It sampled one block every 4,096 visits per core. A separate capture
build saved each row before the profile ring wrapped. Boot and shell setup
were excluded. The same samples went through both versions of
`ace-rank --plan`, including the planner's choice between overlapping tokens.

| Workload | Sampled blocks | Modeled dispatches saved with 84 tokens | With 93 tokens |
| --- | ---: | ---: | ---: |
| APT index decompression, stats and simulated upgrade | 82,308 | 75,984 | 108,384 |
| Simulated installation of xorg and xinit | 48,346 | 42,136 | 52,738 |

Token 93 was selected 11,866 and 3,854 times respectively by the offline
planner. Runtime admission, feedback and interrupted execution can all
reduce the realized savings. These counts measure coverage on training data.
See the [full-system comparison](../../docs/apt-interpreter.md) for timings.

## Selecting a dictionary with full-system measurements

`select_dictionary.py --append` evaluates each suggestion independently at
the next free ID, preserving the existing patterns. The counter array permits
IDs through 127. Explicit `--slot N` selects replacement mode. The tool
regenerates each candidate in a temporary source tree, runs the native
regression harnesses and builds a release CLI. For each workload it runs
the current and candidate dictionaries to the same UART marker with
independent disk clones. Cold and primed plan caches are measured separately.
Each pair alternates which dictionary runs first.

The Alpine workload boots two vCPUs with 1 GiB of RAM. Each run uses a
disposable clone of the bundled `rootfs.ext4` and stops at the root shell
prompt. Build the kernel, initramfs and root filesystem before running it.
After producing `suggestions.txt` with the ranker, run this from the project root.

```sh
python3 scripts/ace/select_dictionary.py --proposals suggestions.txt --append \
  --workloads scripts/ace/alpine-workload.json --output /tmp/alpine-ace-selection
```

The output contains the per-run reports, median paired speed ratios and `selected.ace`. By default a candidate must execute in a measured run, clear a 2% geometric-mean improvement over the current dictionary, and stay within 2% of the current dictionary on every workload and cache condition. This is an engineering decision threshold, not a confidence interval. A failed correctness harness or missed milestone stops selection. Include representative held-out workloads when making a release decision.

The generator also emits `dictionary-manifest.json` with operand types, alias
guards, guest instruction counts, NZCV and control-flow effects, and the
dictionary fingerprint used by the plan cache. Token 61 constructs a page
address and its ADD offset. Tokens 62 and 64 combine an immediate or register
comparison with B.cond. The handler preserves the compare flags on either
branch outcome and calculates the displacement from the branch instruction.
These three entries use slots formerly assigned to lower-scoring sample
patterns. Move pairs and immediate arithmetic pairs forward their first result
locally and omit the first architectural store when the second write replaces it.

The [dispatch and compiler guide](dispatch/README.md) includes the Phosh replay
matrix, measured results, the device tail-call probe, and instructions for
capturing and merging profiles from an instrumented CLI or iOS app.
