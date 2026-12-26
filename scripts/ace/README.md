The shipped dictionary uses archived Phosh hot-PC snapshots in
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

## Selecting a dictionary with full-system measurements

`select_dictionary.py` takes the ranked suggestions, a replacement slot, and a list of held-out full-system workloads. It regenerates each candidate in a temporary source tree, runs the native regression harnesses and builds a release CLI. For each workload it runs the current and candidate ACE dictionaries to the same UART marker with independent disk clones. Cold and primed plan caches are measured separately. Each pair alternates which dictionary runs first. The original guest disks and source dictionary remain available throughout.

The Alpine workload boots two vCPUs with 1 GiB of RAM. Each run uses a
disposable clone of the bundled `rootfs.ext4` and stops at the root shell
prompt. Build the kernel, initramfs and root filesystem before running it.
After producing `suggestions.txt` with the ranker, run this from the project root.

```sh
python3 scripts/ace/select_dictionary.py --proposals suggestions.txt --slot 57 \
  --workloads scripts/ace/alpine-workload.json --output /tmp/alpine-ace-selection
```

The output contains the per-run reports, median paired speed ratios and `selected.ace`. By default a replacement must execute in a measured run, clear a 2% geometric-mean improvement over the current dictionary, and stay within 2% of the current dictionary on every workload and cache condition. This is an engineering decision threshold, not a confidence interval. A failed correctness harness or missed milestone stops selection. Include representative held-out workloads when making a release decision.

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
