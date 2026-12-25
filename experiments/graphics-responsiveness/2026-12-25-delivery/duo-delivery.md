# Alpine desktop on iPhone Duo · December 25, 2026

**Installed build — Phoc 0.57.0-r12 with the original native r1 kernel.** This combination delivered 12.48 guest FPS during switching. It led both passes and reached the requested app 38 times in 40 attempts. Both experimental kernels lost throughput, and neither improved typical input delivery. The simulator build and local runtime now use r1. The r3 kernel overlay remains separate for testing.

## Switching between Text Editor, Home and Calculator

Each pass contains 20 warm app returns and 20 Home taps. Pooled values use all 80 switching taps. Each latency pair reports the median and 90th percentile in milliseconds.

| Phoc and kernel | First FPS | Repeat FPS | Pooled FPS | Focus reached | Tap to focus | Guest input delivery | Render |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| r11 with r1, previous session | 11.72 | 11.34 | 11.54 | 38/40 | 1251 / 1838 | 3.75 / 75.58 | 39.28 / 75.62 |
| **r12 with r1, installed** | **12.46** | **12.51** | **12.48** | **38/40** | **1294 / 1780** | **3.06 / 101.34** | **36.98 / 70.44** |
| r12 with r2, immediate | 9.93 | 11.63 | 10.75 | 35/40 | 1255 / 1551 | 3.38 / 130.60 | 42.47 / 82.11 |
| r12 with r3, delayed | 9.76 | 11.33 | 10.52 | 37/40 | 1367 / 1930 | 10.45 / 355.73 | 41.50 / 98.35 |

The installed build measured 8.2% higher switching throughput than the earlier session. Median focus time rose 43 ms while p90 fell 57 ms. Median time between taps varied from 2.17 s in the earlier session to 2.53 s on the installed build, 2.50 s on r2 and 2.95 s on r3. More time between taps gives a slow return more opportunity to count as a hit. Five r2 misses also bias its successful-return latencies downward. Treat these as observed outcomes from one session per configuration.

Only 111 of 647 intervals in the installed run met the 33.3 ms target for 30 FPS, up from 76 of 644 previously. Rendering alone exceeded the budget on 408 of 727 frames. The typical successful return included 11 intermediate frames and 660 ms spent before or between frames. Guest input delivery measures the delay from the input event timestamp to Phoc's down handler. It includes time waiting for the event loop and cannot isolate kernel IRQ latency.

## Long presentation stalls

| Build | Commit to callback during switching, median / p90 (ms) | Full capture over 100 ms | Over 1 s | Worst (ms) |
| --- | ---: | ---: | ---: | ---: |
| Previous | 13.06 / 23.02 | 32 / 1857 | 3 | 1976 |
| **Installed** | **12.90 / 21.95** | **25 / 1886** | **3** | **1903** |
| Immediate | 13.70 / 25.04 | 22 / 1698 | 4 | 2325 |
| Delayed | 13.74 / 29.43 | 43 / 1753 | 4 | 2222 |

All three installed-build stalls over a second used 1.55–1.58 seconds of Phoc thread CPU time after commit returned. On frame 616, approximately 1.90 seconds elapsed inside the last Wayland dispatch. On frames 944 and 1444, just 2.39 ms and 1.61 ms elapsed there. Most of the delay came earlier in those cases. Across the three r12 boots, Calculator was the visible app on 9 of 11 such stalls. Visibility alone does not identify the client doing the work.

The next measurement should time individual Wayland request handlers, buffer copies, screencopy and repaint callbacks on the Phoc thread. The current markers show that Phoc is busy for much of the delay. They cannot identify the responsible callback.

## Launch and input observations

| Build | First Text Editor (s) | First Calculator (s) | Letters, median (ms) | Calculator digits, median (ms) |
| --- | ---: | ---: | ---: | ---: |
| Previous | 22.06 | 23.23 | 88 | 548 |
| Installed | 18.84 | 22.96 | 106 | 28 |
| Immediate | 22.46 | 25.15 | 161 | 34 |
| Delayed | 23.36 | 25.45 | 110 | 32 |

Letter and digit timings use the first eligible presentation after each down event. The earlier keypad layout differed, so the large change in digit timing cannot be assigned to Phoc. The immediate run's first unlock frame took 9.54 s during startup. Startup readiness varied across runs.

## Identifying the captures

| Directories | Linux release | Configuration |
| --- | --- | --- |
| control and control-repeat | 6.18.60-gcba45104ed53 | Installed, original kernel |
| immediate and immediate-repeat | 6.18.60-g61af6abd80ab | First experiment |
| final and repeat | 6.18.60-g611e70f82a1f | Last experiment |

The verified r12 base image has SHA-256 `fc4cb2d9d063fcc074a99310d63d3653e39ed5b05cf5f8f7d7602d55ef32b173`. The installed runtime has SHA-256 `8f67900d2978d9d8a6fbe6509fa1b0b2b8c6ad34bd243e501fb7b042999ba37d`. The control used the separate state identifier `alpine618control`.

## What changed

The Darwin UML notifier uses the existing translated-execution sequence to interrupt a busy vCPU. It never fabricates a Linux interrupt vector. A shared hint coalesces edges, the original kqueue keeps the events, and the owner clears the hint before collecting them. An interrupt can be served when the cooperative timer is disarmed. Only expiration fires a clock tick. Idle vCPUs retain the existing immediate wake handshake.

The first kernel experiment (r2) requested a translated exit immediately and moved secondary takeover from 20 to 4 ms. In r3, ordinary dispatch has 3 ms to service an edge before an exit is requested. A secondary may take over at 10 ms from the original edge. The two thresholds share one deadline origin. Under host load either wake can arrive later.

Phoc r12 sends Wayland replies before a queued repaint. It accepts at most one extra ready batch when the first batch and flush take under 1 ms. A handler already executing can exceed this budget. The new trace separates the most recent GLib prepare, previous Wayland batch exit, current batch entry and present callback. A thread CPU clock brackets the interval from commit return to the callback.

## Method and verification

Pinecone Release ran on the iPhone Duo simulator with iOS 27.2, two guest CPUs and Alpine Linux 6.18.60. The current trials used the same r12 filesystem and Swift executable, checked before signing or with signatures removed. Each kernel had its own writable guest state. The first 76 taps cover unlock, Text Editor, ten letters, ten deletions, Calculator, ten digits, clear, Home and 40 switching taps. A second set of 40 switching taps continues the same boot. Each repeat CSV contains the first run as well. Count that prefix once.

The analysis uses the [earlier scheduling benchmark](../2026-12-24-scheduling/duo-scheduling.md) and its raster analysis. It counts consecutive guest presentations within each tap's first second, from the end of the down handler up to the next down. FPS is the number of intervals divided by their summed duration. Long stalls use the complete capture. These guest callbacks exclude host GPU completion and physical display timing. A first eligible frame can show a pressed key. Focus requires the requested application in a new frame before the next tap. Latency percentiles include successful returns only. One boot per configuration, varying host load and nonidentical tap spacing limit causal comparisons.

Run `python3 -B measure.py` in this directory. To validate a new UART capture and extract just the benchmark fields, use `python3 -B export.py CAPTURE NEW_DIRECTORY`. The exporter reproduced the earlier 76- and 116-tap results, including both misses. The [kernel replay and test instructions](../../../scripts/native-kernel/irq-delivery/README.md) describe the build and the kqueue harness.

The kernel bridge and console tests passed. Ten sanitizer runs per modified kernel covered 2,000 real idle wakes each, coalescing, contention, a racing edge and clock deadlines. [Immediate wake observations](kqueue-r2.csv) and [delayed wake observations](kqueue-r3.csv) measure when the harness observed sequence changes on a held primary. They include host scheduling and sampling time. The Phoc trace, control, layout, repaint and Wayland batch tests passed, as did the Alpine two-client Wayland test, 19 Swift tests and 36 packaging tests. Alpine verified the signed r12 APK. The installed Phoc binary matched its payload, and the root filesystem passed the offline consistency check.
