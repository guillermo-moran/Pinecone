# Alpine raster and compositing on iPhone Duo · December 24, 2026

**The installed build delivered 15.21 guest presentations per second during switching, up from 9.48.** Median Phoc rendering fell 58%. Only 70 of 431 presentation intervals fit the 33⅓ ms budget for 30 FPS. Returning to a running app took longer.

## Desktop results

Release Pinecone ran on iPhone Duo, iOS 27.2, at 720 × 1280 with two guest CPUs, native UML Linux 6.18.60-gcba45104ed53 and the same Alpine image as the [baseline](../2026-12-24-duo/duo-alpine-benchmark.md). The host executable was reused and re-signed with the rebuilt runtime. The guest packages, animation settings, image quality and state identifier stayed the same.

| Metric | Baseline | First vector pass | Repeat | Installed build |
| --- | ---: | ---: | ---: | ---: |
| Presentations in switch windows | 334 | 320 | 447 | 470 |
| Guest FPS in those windows | 9.48 | 11.81 | 14.24 | **15.21** |
| Render to submit, median / p90 (ms) | 78.2 / 129.5 | 41.7 / 81.7 | 36.0 / 58.2 | **33.1 / 56.9** |
| Phoc thread CPU during render, median (ms) | 63.0 | 26.4 | 22.1 | 20.2 |
| Render start to presentation callback, median (ms) | 92.6 | 61.6 | 49.5 | 48.1 |
| Commit marker to callback, median (ms) | 12.4 | 14.4 | 12.9 | 12.6 |
| Frames with rendering over 33⅓ ms | 330 | 202 | 255 | 230 |
| Warm returns reaching focus before next tap | 20/20 | 17/20 | 20/20 | 19/20 |
| Completed warm return, median / p90 (ms) | 728 / 810 | 1,352 / 1,805 | 1,013 / 1,439 | **961 / 1,180** |
| Intermediate frames before focus, median | 5.5 | 10 | 11 | 10 |
| Spacing between switch taps, median (s) | 1.53 | 2.38 | 1.98 | 1.92 |

The first two vector passes shared a boot. The installed build adds guest FPSR preservation around each tile. Its run used a fresh boot. Host load and input spacing varied, and CPU tests overlapped part of the last boot. The variation between passes cannot be attributed to the status register fix. These rates describe guest callbacks during transitions on a simulator. Physical display refresh and input-to-photon latency remain unmeasured.

| Other interactions | Baseline | First vector pass | Installed build |
| --- | ---: | ---: | ---: |
| Letter tap to next frame, median / p90 (ms) | 202 / 293 | 123 / 550 | 99 / 220 |
| Calculator digit to next frame, median / p90 (ms) | 42 / 73 | 24 / 36 | 25 / 26 |
| Text Editor first focus (s) | 12.94 | 28.65 | 17.57 |
| Calculator first focus (s) | 10.11 | 21.01 | 14.94 |

Each keyboard and keypad group has ten spaced taps. The next eligible frame can show just a pressed key. First launches have only one observation per app per boot.

## What still blocks 30 FPS

On completed warm returns, cumulative render time fell from a median 560 to 368 ms. More frames ran before focus. Cumulative submit-to-callback time rose from 81 to 174 ms, while time before the first render and between presentations and subsequent renders rose from 82 to 340 ms. These medians are calculated independently. The next investigation should trace Home activation, animation callbacks, surface readiness and focus alongside guest vCPU execution. With about 13 ms from commit to presentation, a serial pipeline has about 20 ms left for rendering and scheduling.

**Long stall outside the one-second windows.** Final frame 1332 took 30 ms to render and then 2,407 ms from the pre-commit marker to the presentation callback. Tap 64 (Home) reached Phoc 2,346 ms after its event timestamp. Tap 65 (Editor) followed 148 ms later, before Home had appeared. No Editor request was logged for this attempt. The previous baseline also had a 1,015 ms stall. Add timestamps for commit return, scanout, page flip and callback dispatch to separate blocking from delayed guest execution. These traces cannot identify the cause.

## Host sampling and correctness

Activity Monitor sampled a separate switching sequence before the FPSR fix. Counts below are leaf samples per 1,000 sampling rounds, rounded. There were 2,034 baseline and 1,812 vector rounds. Multiple threads can contribute each round.

| Sample | Baseline | Vector |
| --- | ---: | ---: |
| RasterTile methods | 349 | 86 |
| Memory copies under RasterTile | 138 | 24 |
| avz_native_hot_stream_run | 511 | 496 |
| avz_native_hot_bind_edge | 119 | 109 |

Interpreter dispatch remains the largest active leaf in the sample. An experiment using the execution context's page index directly had mixed results across seven paired runs and was removed.

The ARM64 blend uses NEON and avoids redundant row copies for disjoint mappings. All 2,268 Pixman cases matched both 0.42.2 and 0.46.4. Address and undefined behavior sanitizers passed, as did a scalar-only build. The mapping tests include 80 fault injections with retries and eight no-fault controls. A new CPU regression reproduced saturation leaking into guest FPSR before the fix. The final CPU suite passed.

## Reproduce and audit

From the repository root, run the following commands.

```sh
d=experiments/graphics-responsiveness/2026-12-24-raster
python3 "$d/measure.py"
sh scripts/native-kernel/test-raster.sh
c++ -std=c++20 -O3 -I scripts/native-kernel "$d/raster.cpp" -o /tmp/pinecone-raster-bench
/tmp/pinecone-raster-bench
```

The [flat-buffer benchmark](raster.csv) records medians of five paired runs, each using 24 full-screen passes per case. All 16 output checksums matched. ARGB source-over at full opacity went from 2.609 to 0.230 ms. The fixture excludes guest execution, translation and presentation. For A8 cases the mask replaces constant opacity, so the two opacity labels repeat the same mode.

[Final taps](final/taps.csv) and [final frames](final/frames.csv) cover 76 taps and 1,547 sequential presentations. [Earlier taps](taps.csv) and [earlier frames](frames.csv) cover 116 taps and 1,886 presentations. Each boot has its own clock. Both include paired down/up events and exclude profiling. The installed run used taps 37–76 for ten repetitions of Editor, Home, Calculator, Home. The vector repeat used taps 77–116. The baseline used taps 67–106.

Count frames starting after each down handler finished and presented before the next tap or one second after touch-down, whichever came first. FPS equals the count of consecutive presentation intervals within these windows divided by their summed duration. For focus, search to the next tap for the requested app ID, including after one second. A blank target on an app tap counts as a miss and is excluded from latency percentiles. All reported p90 values use nearest rank.

| Verified installed file | SHA-256 |
| --- | --- |
| Pinecone | `63bb3d26979459c3664098f09fe9e722aab2df1c76a62a3e27fec4fe6ff20a06` |
| Signed KRuntime_6_18_4K | `fed623eff56a8d98a487b0c85eb937adb88a3acb15ae45a87b1e06229f80e82c` |
| Alpine rootfs.ext4 | `14774a636120492a76e3ad6ba15d4b809cd30959bfa321c3e8993698e70c38b7` |
