# Alpine desktop on iPhone Duo · December 24, 2026

**Start with compositing during transitions.** Twenty returns to already open apps took a median 728 ms from Phoc touch-down to the first frame showing the focused target. Within that interval, Phoc spent a median 560 ms in render-to-submit across the intervening frames and target frame. First launches had a separate multi-second delay before the target appeared.

## Live session

Pinecone ran on the iPhone Duo simulator with iOS 27.2, a 720 × 1280 guest display, two guest CPUs and native UML Linux 6.18.60-gcba45104ed53. The Release host and C interpreter runtime were rebuilt from the working tree based on `356bb0c`. The existing Alpine base and writable state `alpine618wake` were retained. The session uses Phosh, Phoc, wlroots Pixman and GTK Cairo. The macOS host reported 26.7.3.

| Milestone | Observed time | Clock and sample |
| --- | ---: | --- |
| First Phoc presentation | 6.55 s | Guest monotonic since boot, one run |
| Phosh ready marker | About 24.2 s | Host elapsed from first kernel log, UART polled every 100 ms |
| First Text Editor launch | 12.94 s | Phoc touch-down to focused app frame, one run |
| First Calculator launch | 10.11 s | Same, one run |

The first presentation precedes shell readiness. Neither boot milestone establishes when Home became usable. The first launches had gaps of 8.67 s and 7.57 s respectively between a presentation and the next render start. The trace cannot apportion those gaps among process startup, loader work, scheduling and client initialization. Measure launch request, exec, toolkit initialization, first Wayland buffer and focus on the same clock before selecting a startup optimization.

## Interaction results

| Workload | Count | Median | p90 | Worst |
| --- | ---: | ---: | ---: | ---: |
| Home to focused Text Editor frame | 10 | 743 ms | 802 ms | 867 ms |
| Home to focused Calculator frame | 10 | 699 ms | 810 ms | 1,159 ms |
| Both warm returns | 20 | 728 ms | 810 ms | 1,159 ms |
| Text Editor on-screen letter to next presentation | 10 | 202 ms | 293 ms | 331 ms |
| Calculator digit to next presentation | 10 | 42 ms | 73 ms | 76 ms |

Each measured presentation comes from a render begun after the touch-down handler finished. Focused frames require the expected app ID in Phoc's focused view list. The keypad and keyboard rows measure the first qualifying frame of any content. This can be a press highlight, cursor blink or unrelated repaint. The simulator showed both ten-character test strings and the ten digits, and the entries were cleared. The records cannot time individual glyphs or the host display. Keyboard and keypad controls also differ in when they respond to press and release.

The median delay from handler end to the next render start was **148 ms for the keyboard and 0.5 ms for Calculator**. Median handler times were 1.2 and 3.0 ms respectively. Instrument Squeekboard input delivery, the editor's text-input commit and repaint scheduling. During a separate burst, only four of ten letters got a distinct qualifying frame before the next down, though the complete text appeared. Those taps stay out of spaced-key percentiles.

## Where the frame time went

Ten cycles went from Home to Text Editor, Home, Calculator and Home. Each active window ends at the earlier of the next down or one second after the current down. The table covers 334 frames wholly within those windows. There are 294 consecutive presentation intervals within the same windows, giving **9.48 guest presentations per second** over their summed duration. This rate describes these transitions only.

| Stage | Median | p90 |
| --- | ---: | ---: |
| Phoc render start to submit | 78.2 ms | 129.5 ms |
| Phoc thread CPU within that stage | 63.0 ms | 89.3 ms |
| Submit to commit marker | 0.028 ms | 0.061 ms |
| Commit marker to presentation callback | 12.4 ms | 20.4 ms |
| Consecutive presentations | 99.3 ms | 153.6 ms |

Render-to-submit alone exceeded 33.3 ms on 330 of 334 frames. Phoc thread CPU accounted for 74% of total wall time within that stage. The median warm return included 5.5 intermediate frames and 626 ms before rendering even began on the target frame. Measure damage area, redundant full-screen passes and overdraw during Home transitions. Preserve exact Pixman rounding and all-or-nothing fault handling when reducing tile copies or specializing common blends.

**Long stall.** Across the entire baseline, frame 1245 took 1,014.6 ms between the pre-commit marker and Phoc's presentation callback. The final Home input arrived during that interval and reached its handler about 866 ms after its guest event timestamp. Median dispatch lag over the 40 switch taps was 2.3 ms. This outlier spans the one-second window boundary and is included here separately. Record guest commit return, virtio scanout, page flip, presentation dispatch and vCPU execution around similar spikes. This trace cannot isolate the blocking operation.

## Host CPU samples

Activity Monitor sampled the simulator's Pinecone process separately during a first Clocks launch and a further switching pass. These samples are excluded from the baseline above. Clocks appeared after 12.10 s with profiling active. Physical footprint was about 2.2 GB in both profiles.

| Leaf function or subset | Clocks launch | Switching |
| --- | ---: | ---: |
| Sampling rounds | 1,240 | 2,034 |
| avz_native_hot_stream_run | 898 | 1,040 |
| RasterTile::composite | 253 | 701 |
| _platform_memmove | 175 | 441 |
| Of those copies, stacks through RasterTile | 106 | 281 |
| avz_native_hot_bind_edge | 213 | 243 |

Counts are sampled thread stacks. Several threads can contribute per round. These counts do not represent wall-time percentages. The raster path accounts for 64% of the switching sample's memory-copy leaves. Start in `scripts/native-kernel/c-engine-raster.hpp` and profile the blend modes, destination reads and row writeback. The interpreter's `Sources/ARM64VizNative/ARM64VizHotStream.inc` also deserves targeted counters for edge rebind frequency, invalidation and guard reuse. Both profiles put every sampled hot-bind leaf under the stream runner.

## Replay and audit

The adjacent CSVs contain one uninterrupted baseline epoch with 1,260 sequential presentation IDs and 106 paired taps. There were no explicit Phoc dropped-frame records. This says nothing about missed display deadlines. All timings in the CSVs use guest microseconds except the millisecond event timestamp. Frame `guestUs` is the guest monotonic time inside Phoc's presentation callback. Its optional input sequence is a temporal association only.

1. Start from the lock screen, tap unlock, launch Text Editor, type ten letters in a burst and erase them. Repeat with spaced presses about 1.5 s apart. Clear again.
2. Recheck Home icon positions after dynamic app discovery. The initial ten icons expanded to thirteen. Taps 44, 46, 48, 50 and 52 requested Foot Server at the former editor position. The CSV preserves these attempts. Exclude taps 43–53 from the switch cohort. Align the initial app manifest and later discovery filter to avoid moving targets.
3. Launch Calculator, enter ten digits at the spaced rate and clear them. Return Home. Alternate the two open apps through Home for ten cycles. Match each target against lifecycle and focused-frame IDs.
4. Join `taps.csv` to `frames.csv` by `firstFrame` or `firstFocusedFrame`. Subtract `downUs` from the selected frame's `guestUs`. A blank first frame means none completed before the next tap. Use the median and nearest-rank p90. Use taps 23–32 for spaced letters, 55–64 for digits and 67–106 for switch windows. For warm returns, use only the 20 app taps and follow through first focus even when that takes longer than a second.

This is a single simulator session with guest tracing enabled. It provides an engineering baseline. A physical-device comparison, a prior-build speedup and formal interaction acceptance remain unmeasured.

| Verified installed component | SHA-256 |
| --- | --- |
| Pinecone | `50257ebddfd0f722aa2c43cd274f864b37ffee4cd53c30402aca99359a2c9578` |
| Signed KRuntime_6_18_4K | `df46b89d0cabccdc8548a6e516858517f4b9e652c087d25997180d578d682d07` |
| Alpine rootfs.ext4 | `14774a636120492a76e3ad6ba15d4b809cd30959bfa321c3e8993698e70c38b7` |
