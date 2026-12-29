# Alpine desktop on the closed Duo simulator · December 28, 2026

**30.31 guest FPS across 40 warm transitions.** The two runs averaged 29.24 and 31.41 FPS. Of 942 intervals, 725 met the 33⅓ ms budget (77.0%). The previous two runs averaged 31.14 FPS. The difference between the two new runs is larger than the change in the pooled rate, so these runs alone do not establish a regression.

| Measurement | Dec 25 pooled | Run 1 | Run 2 | Dec 28 pooled |
|---|---:|---:|---:|---:|
| Warm guest FPS | 31.14 | 29.24 | 31.41 | 30.31 |
| Within budget | 740/944 | 349/460 | 376/482 | 725/942 |
| Intervals over 100 ms | 66 | 35 | 33 | 68 |
| Home FPS | 34.69 | 32.10 | 35.01 | 33.52 |
| Calculator FPS | 30.06 | 28.35 | 30.34 | 29.35 |
| Second shortcut FPS | 26.73 | 25.54 | 26.96 | 26.25 |
| Frame interval, ms | 16.86 / 73.44 | 17.38 / 84.88 | 17.21 / 82.86 | 17.29 / 83.43 |
| Tap to next frame, ms | 82.41 / 100.28 | 72.48 / 93.54 | 66.51 / 95.37 | 72.48 / 95.37 |
| Calculator focus, ms | 260.41 / 277.86 | 270.68 / 308.33 | 270.16 / 282.28 | 270.42 / 301.42 |
| Render elapsed, ms | 1.74 / 5.35 | 1.98 / 7.00 | 1.82 / 5.15 | 1.90 / 6.22 |
| Submit to callback, ms | 13.88 / 19.85 | 13.45 / 20.31 | 13.45 / 18.89 | 13.45 / 19.69 |

Times show median / 90th percentile. Cold Calculator launches took 9.65 and 11.93 seconds. Cold Text Editor launches took 10.79 and 11.18 seconds. Neither boot logged a virtio GPU response of `0x1203`.

## Where time went on the 217 late frames

| Stage | Median, ms | 90th percentile, ms |
|---|---:|---:|
| Previous presentation callback to repaint queued | 62.06 | 124.59 |
| Repaint queued to Phoc dispatch | 0.24 | 1.29 |
| Dispatch to render start | 0.02 | 1.30 |
| Render start to submission | 1.97 | 10.27 |
| Submission to presentation callback | 12.24 | 25.88 |

The largest gap occurred before Phoc queued the next repaint. That interval can include intentional idle time, client work, guest scheduling and waiting for a display event. To distinguish them, correlate client damage and buffer commits with the output frame event and vCPU wake timestamps. The second shortcut accounted for 31 of the 68 intervals over 100 ms, making that transition a useful first case.

## How this was measured

Two separate Alpine boots on the closed iPhone Duo simulator in iOS 27.2 used a 464 × 675 Metal display, two vCPUs and 2 GiB of guest RAM. The test host used a copy of the current Pinecone iOS sources, the installed app build’s Release library objects, and a separate app identifier and new writable overlay per boot. The native Linux 6.18.60 runtime and both Mesa frameworks matched the installed Pinecone build by Mach-O UUID. The measurements cover this native simulator configuration. They do not exercise the full-system VirGL scanout path or physical display timing.

The [December 25 protocol](../2026-12-25-repaint/repaint.md) and its [unchanged touch driver](../2026-12-25-repaint/Replay.swift) unlock the desktop, launch Calculator and Text Editor, and return Home after each. Each boot then runs five cycles of Calculator, Home, the second shortcut and Home. After launcher reordering the second shortcut requested `foot-server.desktop`. Its FPS measures the transition, without assuming a terminal reached focus.

For each warm tap the first one-second window includes Phoc presentations whose render began after the touch handler finished. Only consecutive intervals inside a window count. The rate divides the pooled interval count by their summed duration. This excludes idle time between transitions. Tap response measures time to the first qualifying presentation, which can be button feedback. Calculator focus measures time to the first presentation listing the Calculator app ID. Cold launches use the same app-ID rule. Each run passed the trace checks for a single epoch, sequential frame IDs, 25 down/up pairs and zero trace-drop events.

## Reproducing the numbers

Run `python3 experiments/graphics-responsiveness/2026-12-28-duo/compare.py` from the repository root. It compares the two saved [December 25 runs](../2026-12-25-repaint/) with [run 1](closed-1.csv) and [run 2](closed-2.csv). Each CSV retains the original timing and app ID fields plus Phoc’s `readyUs` and `dispatchUs`. The original [measurement script](../2026-12-25-repaint/measure.py) independently checked the per-run results. The full serial logs and the test host are excluded.
