#!/usr/bin/env python3
"""Compare the two closed-Duo replays to the December 25 warm-switch workload."""
import csv
from collections import defaultdict
from math import ceil
from pathlib import Path
from statistics import median

HERE = Path(__file__).resolve().parent
PREVIOUS = HERE.parent / "2026-12-25-repaint"


def collect(path, times):
    with path.open() as stream:
        rows = [
            {k: int(v) if v and k != "apps" else v for k, v in row.items()}
            for row in csv.DictReader(stream)
        ]
    frames = [r for r in rows if r["frameID"]]
    taps = [r for r in rows if r["handlerEndUs"]]
    assert [r["frameID"] for r in frames] == list(range(1, len(frames) + 1))
    assert [r["inputSequence"] for r in taps] == list(range(1, 50, 2))

    for i, tap in enumerate(taps):
        start = tap["guestUs"]
        end = taps[i + 1]["guestUs"] if i + 1 < len(taps) else start + 2_700_000
        group = [f for f in frames if f["renderUs"] >= tap["handlerEndUs"] and f["guestUs"] < end]
        if i in (1, 3):
            name = "Calculator" if i == 1 else "TextEditor"
            first = next(f for f in group if "org.gnome." + name in f["apps"].split("|"))
            times["cold " + name].append(first["guestUs"] - start)
        if i < 5:
            continue
        action = ("Calculator", "Home", "Shortcut", "Home")[(i - 5) % 4]
        window = [f for f in group if f["guestUs"] < start + 1_000_000]
        assert len(window) >= 2
        times["tap to next frame"].append(group[0]["guestUs"] - start)
        if action == "Calculator":
            first = next(f for f in group if "org.gnome.Calculator" in f["apps"].split("|"))
            times["Calculator focus"].append(first["guestUs"] - start)
        for f in window:
            times["render"].append(f["submitUs"] - f["renderUs"])
            times["submit to callback"].append(f["guestUs"] - f["submitUs"])
        for a, b in zip(window, window[1:]):
            dt = b["guestUs"] - a["guestUs"]
            assert dt > 0
            times["all"].append(dt)
            times[action].append(dt)
            if dt * 30 > 1_000_000:
                times["late wait"].append(b["renderUs"] - a["guestUs"])
                times["late render"].append(b["submitUs"] - b["renderUs"])
                times["late post"].append(b["guestUs"] - b["submitUs"])
                if b.get("readyUs") and b.get("dispatchUs"):
                    times["late before ready"].append(b["readyUs"] - a["guestUs"])
                    times["late ready to dispatch"].append(b["dispatchUs"] - b["readyUs"])
                    times["late dispatch to render"].append(b["renderUs"] - b["dispatchUs"])


def report(label, paths):
    times = defaultdict(list)
    for path in paths:
        collect(path, times)
    print(label)
    for key in ("all", "Calculator", "Home", "Shortcut"):
        values = times[key]
        on_time = sum(t * 30 <= 1_000_000 for t in values)
        print(f"{key:24} {1e6 * len(values) / sum(values):6.2f} FPS   "
              f"{on_time}/{len(values)} on time   {sum(t > 100_000 for t in values)} over 100 ms")
    print("Duration in ms                 N   median      p90")
    for key, values in times.items():
        p90 = sorted(values)[ceil(.9 * len(values)) - 1]
        print(f"{key:26} {len(values):5} {median(values)/1000:8.2f} {p90/1000:8.2f}")
    print()


if __name__ == "__main__":
    report("Previous", [PREVIOUS / "scaled.csv", PREVIOUS / "scaled-repeat.csv"])
    runs = [HERE / "closed-1.csv", HERE / "closed-2.csv"]
    for run in runs:
        report(run.name, [run])
    report("Current", runs)
