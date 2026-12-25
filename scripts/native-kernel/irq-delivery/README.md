# Darwin UML descriptor delivery experiment

The [Duo measurements](../../../experiments/graphics-responsiveness/2026-12-25-delivery/duo-delivery.md)
favor the original r1 kernel with Phoc r12. The instructions below reproduce
the slower r3 kernel for investigation. The simulator stays on r1.

This is the Pinecone overlay for the 4 KiB ARM64 Linux 6.18.60 kernel.
It extends the replayed Kernarium tree pinned in the parent directory.
The host bridge ABI and the vCPU interrupt vector table stay unchanged.

An idle CPU gets the existing kqueue wake immediately. If no dispatch has
begun after 3 ms, the notifier sets one shared hint and advances CPU 0's
translated execution sequence. A busy CPU checks
the hint after the entry snapshot and at cooperative exits, even if its clock
is disarmed. The dispatch token holder clears the hint before collecting
the real edges. Only an expired clock calls the timer handler.

At 10 ms from the original edge the notifier asks an idle secondary to help.
With no idle secondary it can advance CPU 1's sequence once for that batch.
The timer and idle paths still provide fallback coverage. Neither the
threshold nor a sequence change guarantees a host scheduling deadline.

## Replay and test

From the project root, set KERNARIUM to the pinned runtime checkout and
LINUX to its replayed Linux source. Use a new output path on a case-sensitive
volume for the upstream producer. Run these commands on macOS.

```sh
overlay=scripts/native-kernel/irq-delivery
out="$PWD/.build/delivery-replay"
"$overlay/test.sh" "$LINUX"
"$overlay/prepare.sh" "$KERNARIUM" "$LINUX" "$out"
"$overlay/test.sh" "$out/linux"
```

The preparation script clones the base, applies the overlay in the separate
checkout, verifies its tree against an independent series replay and writes
a producer configuration. The regression uses real Darwin kqueues, a pipe
and a notifier thread with stubbed guest handlers and clock state. It also
exercises an interrupt arriving after the dispatch owner has polled.

Use the existing Darwin UML toolchain, including LLVM clang, ld.lld, the
Apple host compiler and the prepared host tools. Set UML_KERNEL_CC,
UML_KERNEL_HOST_CC and UML_KERNEL_LD for that toolchain, plus OBJCOPY to
the absolute path of its llvm-objcopy.

```sh
export UML_KERNEL_HOST_TOOLS_PREFIX="$KERNARIUM/.build/dependencies/kernel-host-tools"
line="$out/producer/kernel/mainline-6.18/build"
"$line/build-kernel.sh" --build "$out/kbuild" --slice arm64 --jobs 6
python3 "$line/publish-artifact.py" --source "$out/linux" --build "$out/kbuild" \
    --objcopy "$OBJCOPY" --output-root "$out/kernels" --release-id pinecone-6.18.60-r3
```

Use the resulting mainline-6.18-arm64-4k-pinecone-6.18.60-r3 directory
as the kernel artifact argument to the parent build-simulator.sh script.
The companion guest package is phoc-0.57.0-r12.
