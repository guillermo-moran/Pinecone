# Alpine scheduling on iPhone Duo

**The installed release measured 11.72 guest FPS during app switching and 11.34 on repeat.** The earlier raster build reached 15.21 FPS. The interpreter microbenchmark improved substantially for long loops. The desktop stayed below 30 FPS, and the traces now show where the longest pauses occurred.

## Desktop results

Pinecone ran on the iPhone Duo iOS 27.2 simulator with the release host, native UML Linux 6.18.60-gcba45104ed53, two guest CPUs and a 720 × 1280 launch configuration. The same Swift host executable was re-signed with each runtime. The comparison build used the old disk with exactly the same runtime as the installed build after removing signatures. Each full trial started with a fresh guest boot. The simulator window scale and time between taps varied from the [earlier run](../2026-12-24-raster/duo-raster.md).

| Measurement | Earlier raster | Installed r11 | r11 repeat | Priority trial | r10 on new host |
| --- | ---: | ---: | ---: | ---: | ---: |
| Guest FPS during switching | 15.21 | 11.72 | 11.34 | 9.60 | 11.61 |
| Presentation intervals within 33⅓ ms | 70/431 | 39/340 | 37/304 | 17/277 | 13/301 |
| Render median / p90 (ms) | 33 / 57 | 40 / 73 | 39 / 81 | 52 / 94 | 45 / 77 |
| Render thread CPU median (ms) | 20.2 | 24.6 | 25.9 | 32.3 | 28.2 |
| Commit to callback median (ms) | 12.6 | 12.8 | 13.4 | 13.4 | 14.1 |
| Warm returns reaching focus | 19/20 | 20/20 | 18/20 | 20/20 | 20/20 |
| Completed warm focus median / p90 (ms) | 961 / 1,180 | 1,131 / 1,452 | 1,281 / 2,063 | 1,477 / 2,003 | 1,263 / 1,549 |
| Median switch tap spacing (s) | 1.92 | 2.16 | 2.17 | 2.75 | 2.81 |
| Maximum commit to callback across each capture (ms) | 2,407 | 1,735 | 1,976 | 2,824 | 1,957 |

The r11 and r10 guest FPS values on the new host were within the spread of the two r11 trials. Warm focus improved in the first r11 trial and took about the same time as r10 on repeat. There is no reliable desktop speedup here. The priority trial requested user-initiated service for the two vCPU carriers and user-interactive service for the interrupt notifier. It still had three stalls over a second, so that change was removed.

| Fresh-boot interaction | Earlier raster | Installed r11 | Priority trial | r10 on new host |
| --- | ---: | ---: | ---: | ---: |
| Text Editor first focus (s) | 17.57 | 22.06 | 23.60 | 29.72 |
| Calculator first focus (s) | 14.94 | 23.23 | 21.87 | 28.64 |
| Letter tap to first eligible frame, median (ms) | 98.6 | 88.4 | 112.2 | 119.5 |
| Calculator digit to first eligible frame, median (ms) | 24.6 | 547.5 | 462.8 | 525.9 |

Each key group had ten spaced taps. A first eligible frame may show just a pressed key. Calculator's median wait from touch down to Phoc's frame-ready event was 517 ms in the installed run. The r10 comparison reproduced the slow response. Each app launch has one observation per boot. Phoc had used 7.4–14.7 seconds of thread CPU by its first render across these boots, so the comparisons also reflect substantial variation in host execution speed.

## Where frames waited

The installed run had 380 presentations inside the switching windows. All 380 had ordered guest timestamps.

| Guest stage | Median (ms) | p90 (ms) |
| --- | ---: | ---: |
| Output ready to repaint dispatch | 0.48 | 2.57 |
| Repaint dispatch to render start | 1.30 | 3.67 |
| Render start to submit | 40.31 | 73.33 |
| Submit to commit | 0.06 | 8.65 |
| Commit call to return | 0.96 | 2.21 |
| Commit call to reported flip | 8.83 | 16.31 |
| Reported flip to Phoc callback | 1.92 | 9.82 |

Commit duration overlaps time to flip. Treat the two measurements independently. Rendering alone exceeded the 33⅓ ms frame budget in 230 of 380 frames. Most frames spent little time in the GLib queue. The long tail was different.

| Installed build frame | Commit returned (ms) | Flip reported (ms) | Additional time to callback (ms) |
| --- | ---: | ---: | ---: |
| 668 | 1.51 | 17.64 | 1,716.93 |
| 1478 | 0.79 | 7.48 | 1,951.44 |
| 1617 | 0.76 | 1.76 | 1,974.60 |

All three pauses over a second occurred after the reported flip. The latter two coincided with delayed Home input and missed app returns. The next useful trace would correlate guest DRM event delivery, Phoc runnable time, Wayland event processing and vCPU wakeups. These timestamps cannot tell which one caused the delay. Host GPU completion, physical refresh and input-to-photon latency were outside the measurement.

## Interpreter dispatch

The checked two-instruction ADD and branch loop used the same optimized C test harness with both engines. Each entry is the median of three runs of 120 measured samples per loop length, after warming the cache. Each sample covers approximately 32,768 blocks. The 64-link interrupt polling interval is unchanged. Link proofs stay live until an observer or revocation. A 256-entry list now sheds its last 64 entries on overflow, and indirect replacement uses a slot index.

| Distinct blocks | Earlier ns/block | Installed ns/block |
| ---: | ---: | ---: |
| 16 | 2.176 | 2.185 |
| 64 | 2.191 | 2.192 |
| 96 | 13.818 | 2.292 |
| 160 | 13.814 | 2.313 |
| 256 | 15.339 | 2.373 |
| 320 | 17.667 | 9.631 |

Short loops showed little change. The 96-block case was 6.0× faster and the 320-block case was 1.8× faster. This intentionally stresses dispatch and excludes decoding and desktop work.

## Reproduction and verification

Run `python3 -B measure.py` here. The script reuses the [raster analysis](../2026-12-24-raster/measure.py). Each of the three full runs had 76 paired taps and 22 app requests. The repeat continued the first boot for another 40 taps. Its files include the first trial for continuous frame IDs. The analysis uses taps 37–76 or 77–116 for switching. Count only consecutive guest callbacks within a single tap's first second, after the down handler ends and before the next tap. Divide interval count by total interval time. Count an app return as complete if the target appeared in a new frame before the next tap. Maximum stalls use the full trace, including intervals outside the one-second windows.

The installed release uses the separate `alpine618sched` state. The original `alpine618wake` state was preserved. The signed app, runtime and disk hashes were checked again after reinstalling the chosen build. The active disk matched the staged disk. Phoc r11 and the ABI 4 display library were built with Alpine's packaging tools. The latter's versioned binary matched Alpine's signed package byte for byte. The old wlroots still loads ABI 3.

The native C suite passed, including revocation, interrupt, cache lifetime and precise budget cases. AddressSanitizer and UndefinedBehaviorSanitizer passed on linked streams and 1,000 mock texture updates. The scheduler, trace, layout, two-client Wayland wakeup and packaging regressions passed. The launcher was left on Alpine Home.
