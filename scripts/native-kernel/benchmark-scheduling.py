#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare fresh Pinecone simulator launches through the guest Phosh marker."""
import argparse
import os
from pathlib import Path
import plistlib
import statistics
import subprocess
import time

BUNDLE = "me.gmoran.pinecone.smptest"
MARKER = b"Phosh ready after"


def run(device, app, mode):
    def simctl(action, *args, env=None, check=True):
        return subprocess.run(
            ["xcrun", "simctl", action, device, *args],
            env=env, check=check, stdout=subprocess.PIPE, text=True, timeout=120
        ).stdout.strip()

    # Refuse to replace an existing installation, even with this test-only ID.
    apps = simctl("listapps")
    if BUNDLE in apps:
        raise SystemExit(f"{BUNDLE} is already installed. Use a clean test simulator.")
    simctl("install", str(app))
    try:
        data = Path(simctl("get_app_container", BUNDLE, "data"))
        log = data / "Library/Caches/pinecone-uart.log"
        environment = dict(os.environ, SIMCTL_CHILD_PINECONE_ADAPTIVE_SMP=str(mode))
        start = time.monotonic()
        simctl("launch", BUNDLE, env=environment)
        while time.monotonic() - start < 120:
            if log.is_file():
                output = log.read_bytes()
                if MARKER in output:
                    elapsed = time.monotonic() - start
                    print(f"{'adaptive' if mode else 'fixed'} {elapsed:.3f} s", flush=True)
                    return elapsed
                if b"Kernel panic" in output:
                    raise RuntimeError("Guest kernel panic")
            time.sleep(0.1)
        raise TimeoutError("Phosh did not report ready within two minutes")
    finally:
        simctl("terminate", BUNDLE, check=False)
        simctl("uninstall", BUNDLE)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device", help="UDID of a booted iOS simulator")
    parser.add_argument("app", type=Path)
    parser.add_argument("--order", default="0110", choices=["01", "10", "0110", "1001"])
    args = parser.parse_args()
    app = args.app.resolve(strict=True)
    if plistlib.loads((app / "Info.plist").read_bytes())["CFBundleIdentifier"] != BUNDLE:
        parser.error(f"Use a benchmark-only build with PRODUCT_BUNDLE_IDENTIFIER={BUNDLE}")
    if not (app / "NativeKernel/alpine/manifest.json").is_file():
        parser.error("This build does not include native Alpine")
    results = [[], []]
    for setting in args.order:
        mode = int(setting)
        results[mode].append(run(args.device, app, mode))
    fixed, adaptive = map(statistics.median, results)
    print(f"Median change in launch time {100 * (adaptive / fixed - 1):+.1f}%")


if __name__ == "__main__":
    main()
