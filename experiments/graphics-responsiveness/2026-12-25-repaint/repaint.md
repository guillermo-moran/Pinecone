# Alpine desktop on the closed Duo · December 25, 2026

The final build averaged **31.14 guest FPS** across two fresh boots. The baseline was 14.83 FPS. Of 944 intervals in the final runs, 740 fit within 33⅓ ms. Frame delivery still varies by action.

| Guest measurement | Original | Final | Repeat |
| --- | ---: | ---: | ---: |
| Warm transitions, FPS | 14.83 | 30.14 | 32.18 |
| Intervals within budget | 22/225 | 359/463 | 381/481 |
| Calculator, FPS | 13.60 | 29.19 | 30.95 |
| Home, FPS | 16.95 | 34.02 | 35.38 |
| Second shortcut, FPS | 12.32 | 25.08 | 28.43 |
| Frame interval, ms | 50.73 / 120.48 | 16.93 / 82.69 | 16.84 / 66.66 |
| Render elapsed, ms | 33.33 / 60.54 | 1.82 / 7.11 | 1.64 / 3.92 |
| Render CPU, ms | 30.61 / 31.62 | 1.74 / 2.51 | 1.61 / 2.18 |
| Submit to callback, ms | 10.55 / 17.97 | 13.88 / 20.43 | 13.88 / 18.40 |
| Tap to next frame, ms | 82.12 / 132.53 | 82.41 / 100.18 | 76.89 / 100.28 |
| Calculator focus, ms | 363.06 / 429.93 | 268.54 / 277.86 | 257.38 / 311.12 |
| Late frame wait, ms | 1.27 / 59.55 | 60.32 / 139.63 | 54.30 / 134.69 |
| Late frame render, ms | 38.01 / 61.68 | 2.09 / 10.32 | 1.77 / 8.00 |

Times show median / 90th percentile. Calculator focus is the first frame containing the focused Calculator after each of five warm taps per run. Late frames have intervals above 33⅓ ms. Wait is the gap from the previous presentation callback to render start. It can include client work, intentional idle time and scheduling delays. The trace alone cannot separate these causes.

## Comparison runs

The original build used the same screen size and compositor. Native nearest-neighbor scaling alone reached 30.02 and 29.20 FPS (accelerated.csv and repeat.csv). An additional run while compiling Alpine reached 26.99 FPS (compiling.csv). Moving frame callbacks earlier in a temporary Phoc build gave 30.25 FPS (early.csv), with a median wait of 56.69 ms on late frames. This was too close to the other results to establish a scheduling benefit. The final build retains Phoc r13 and uses both scaling filters (scaled.csv and scaled-repeat.csv). The runs do not isolate the incremental effect of bilinear filtering from normal host variation.

## What changed

A per-layer profiling build showed a Calculator buffer of 486 × 616 being resized to 463 × 587. In one frame, that layer alone took 44.8 ms of compositor CPU time. It was drawn even during parts of the Home animation. The old native path handled unscaled images, leaving this work to interpreted Pixman.

The new path samples positive, axis-aligned nearest-neighbor and bilinear transforms on the host, then uses the same blend as unscaled images. It keeps the guest resolution, scale-to-fit, animations and filter selection. A separate capability probe preserves compatibility with older hosts. The iOS host also limits UART-driven SwiftUI updates to the console and reserves Linux suspension for actual backgrounding.

## How to reproduce

Use the closed iPhone Duo simulator on iOS 27.2 with a 464 × 675 guest display, two vCPUs, native UML Linux 6.18.60 and Phoc 0.57.0-r13. Build a separate release host for testing. In a temporary copy of the host sources, append [Replay.swift](Replay.swift) to MobileOSHostModel.swift and add `Task { await self.replay(session) }` after `nativeKernelSession = session`. Use a separate bundle identifier and fresh guest overlay. The baseline host called the console property `terminalText`. The current host uses `terminal.text`.

The driver injects 55 ms contacts via the native guest touchscreen interface. It unlocks, opens Calculator and Text Editor once each, then replays five cycles at 2.7 s per tap. The warm cycle taps Calculator, Home, a second launcher location, then Home again. After the launcher rearranged, that second location requested foot-server. Only Calculator returns have a verified target for the focus metric.

The measurement uses taps 6–25. A frame qualifies when Phoc began rendering after the down handler finished and the callback arrived before the next tap. Each one-second window starts at touch down. The rate is the number of consecutive intervals within windows divided by their summed duration. This excludes gaps between windows and includes long gaps inside each animation window. The first qualifying frame can show only button feedback. Guest presentation callbacks do not measure physical display refresh or touch-to-photon latency.

Run `python3 measure.py` for the saved timings. For a new run pass the simulator's pinecone-uart.log and an output CSV filename. The extractor keeps only timing fields and app IDs, checks the 25 down events and verifies that frame IDs are contiguous. The test host and per-layer probes are excluded from the normal build.


## Correctness

The native tile tests matched system Pixman on 2,268 unscaled and 288 scaled comparisons, including the observed Calculator dimensions. The same suite passed with AddressSanitizer and UndefinedBehaviorSanitizer. Memory tests exercise failed translations, aliasing, retry and pixels split between nonadjacent physical pages. Unsupported transforms and out-of-bounds samples remain on the standard Pixman path.
