# Pinecone64 package workload comparison

## Results

**Keep the candidate experimental.** The independent Raspberry Pi repository
update took 8.7% longer on average. Both run orders showed a slowdown.
This matters more for first-run updates than the narrower training results.

The combined time for six package tasks fell in all three pairs.
The median total went from 54.539 to 53.252 seconds, a 2.4% reduction.
Most of the improvement came from the X11 dependency simulation. In that
test the first pair differed by only 47 ms, while the other pairs differed
by more than two seconds. Index processing alone was effectively flat.

Each cell lists the three elapsed times in seconds in trial order.
Percentages compare medians. The total is calculated separately for each
trial before taking the median. The [raw timing file](apt-interpreter.csv)
includes step counts rounded down to millions of guest instructions.

| Workload | Baseline | Candidate | Time change |
| --- | --- | --- | ---: |
| XZ | 3.529 / 4.387 / 3.663 | 3.560 / 3.410 / 3.436 | −6.2% |
| gzip | 1.195 / 1.098 / 1.072 | 1.075 / 1.185 / 1.090 | −0.7% |
| Zstandard | 0.985 / 0.997 / 1.214 | 1.091 / 1.131 / 0.966 | +9.4% |
| Package statistics | 13.164 / 15.060 / 12.445 | 13.194 / 13.788 / 12.868 | +0.2% |
| Simulated upgrade | 17.356 / 18.228 / 16.953 | 16.802 / 19.817 / 17.120 | −1.4% |
| Simulated X11 install | 17.577 / 18.914 / 19.192 | 17.530 / 16.761 / 16.554 | −11.4% |
| **Total** | **53.806 / 58.684 / 54.539** | **53.252 / 56.092 / 52.034** | **−2.4%** |

The Zstandard slowdown is 94 ms at the median. Variability is large relative
to that difference. Three pairs on one Mac cannot establish a reliable
gain or regression on an iPhone. The results also cannot separate the
effects of the individual optimizations. Before promoting the combined
change, compare the memory and vector changes separately from ACE and
trace dispatch, using isolated cache files and an independent workload.

## Independent package update

For a separate test the guest ran a real `apt-get update` using a local
file mirror of Raspberry Pi's Trixie repository. It contained the signed
InRelease and the 514,873-byte arm64 Packages.gz. APT verified the index,
processed it and wrote the XZ package list. Each boot used a separate
empty ACE cache. The two pairs ran in opposite orders. The timed command
excluded both setup and the subsequent `apt list --upgradable` check.

| Elapsed seconds | Baseline first | Candidate first | Mean change |
| --- | ---: | ---: | ---: |
| Update, baseline → candidate | 42.356 → 47.882 | 44.718 → 46.799 | +8.7% |
| List upgrades, baseline → candidate | 10.269 → 12.791 | 11.155 → 11.036 | +11.2% |

All four runs completed successfully and reported 17 upgradable packages.
The update averaged 43.537 seconds on the baseline and 47.341 seconds
on the candidate. Counts stayed close to 2.79 billion guest instructions
in both builds. This points to less throughput during the update, although
two pairs cannot identify a specific cause. This test covers a single
repository and excludes network downloads and the rest of DietPi setup.

## Standalone interpreter

Pinecone64's `examples/InterpreterBenchmark` ran twice per build in
baseline, candidate, candidate, baseline order. Each entry below is the
mean of the two reported seven-sample medians in ns per instruction.
The harness checks register values and instruction counts. The SIMD test
measures broadcast, so it does not directly measure the new lane operations.

| Loop | Baseline | Candidate | Time change |
| --- | ---: | ---: | ---: |
| Single step | 115.955 | 114.485 | −1.3% |
| 64-instruction slices | 6.000 | 5.735 | −4.4% |
| Integer branch | 4.520 | 4.525 | +0.1% |
| SIMD broadcast | 5.005 | 4.730 | −5.5% |
| RAM load and store | 7.720 | 7.185 | −6.9% |

An isolated stage-1 translation test performed 200,000 paired stores
and loads per trial, verifying both values. Across four pairs the median
time per store/load pair fell from 31.53 to 17.36 ns for 32-bit elements
and from 33.07 to 18.23 ns for 64-bit elements. This microbenchmark
exercises the direct RAM path and excludes guest instruction dispatch.

## Scope

The baseline was Pinecone64 `f852793` in ARM64Viz `9b3af50`. The candidate
combines the [DietPi ACE additions](../scripts/ace/README.md#dietpi-package-workloads)
with faster RAM pairs, translation misses, bit operations, NEON operations,
trace endings and hot-PC sampling. Both versions execute the guest's APT and
compression libraries inside the interpreter. There are no guest patches,
host codecs, JIT code, or new guest devices in the candidate.

This experiment leaves the sparse-memory execution engine separate. It
applies prepared instruction groups to validated full-system traces using
the existing MMU path. A branch terminates a group. The next block still
requires validation. CPU flags remain observable after comparisons and
checkpoint timing is unchanged. A scan for adjacent independent flag
writers found four cases among 774,855 sampled instruction words, counting
ADD/SUB and logical flag-setting forms. That narrow case alone provides
little incentive to introduce deferred flag state.

## Method

- Apple Silicon macOS, Apple Clang 21.0.0, `-O3 -DNDEBUG`. Rebuilt all four
  native interpreter C objects for each version and linked them to the same
  Release Swift objects and Pastel kernel. The CPU profiling build that
  exported sampled instructions was separate from the timed builds.
- Four emulated cores, 1 GiB guest RAM, DietPi ARMv8 Trixie Quick shell.
  Each boot used a fresh 4 GiB card and no network. The host ran one VM at
  a time with at most one million instructions and 16 ms per call. Timings
  run from sending each command to seeing its serial completion marker.
  Disk staging, SwiftUI and shell startup are outside the package totals.
- Three pairs in baseline/candidate, candidate/baseline, baseline/candidate
  order. Only the guest card was reset on every boot. ACE used its normal
  process cache, which rejects mismatched dictionary versions. Some runs
  used a sandbox cache and others the regular macOS cache. These
  measurements include scheduling and cache noise.
- Both versions used the first 4,000 stanzas of Debian Trixie's arm64 main
  Packages index. The guest ran `/usr/lib/apt/apt-helper cat-file` on XZ,
  gzip and Zstandard copies piped to `wc -c`, followed by `apt-cache stats`
  and `apt-get -s upgrade` against the XZ index. The decompressed lengths
  must be 3,080,141 bytes, with 10,981 package names and zero upgrades.
- A separate card contained a 314-stanza dependency subset for X11.
  `apt-get -s install xorg xinit` must report 128 new packages. Both APT
  simulations exercise dependency resolution and exclude installing packages.
  The training and timed runs share these inputs.

### Input fingerprints

| Input | SHA-256 |
| --- | --- |
| DietPi_RPi234-ARMv8-Trixie.img.xz | `eb60e9b6afe90ee1173ed03cd9115c09da93b902a846d1ee25366f37ade56779` |
| Debian trixie/main/binary-arm64/Packages.xz | `5b9a010e6730e4019e90fcb81c92ad59f061955890d691b7d111637d3f8d3dab` |
| Raspberry Pi trixie/InRelease | `c762a9afdca3636a38f7a25e365405898fe204c85c4ab7fea28cdb142a445ff3` |
| Raspberry Pi trixie/main/binary-arm64/Packages.gz | `6a3deb12b04746298a8a80706d8da28c377a245065dab62f762bc0d46b54b3ad` |
