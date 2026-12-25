"""Time two full-system compiler builds to identical guest UART milestones."""
import argparse
import json
import statistics
import tempfile
from pathlib import Path

from select_dictionary import binary_hash, guest_run, save


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("control", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--workloads", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--pairs", type=int, default=3)
    args = parser.parse_args()
    if args.pairs < 2:
        parser.error("--pairs must be at least two to alternate run order")
    binaries = {"control": args.control.resolve(strict=True), "candidate": args.candidate.resolve(strict=True)}
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    workloads = json.loads(args.workloads.read_text())
    results = {"binaries": {key: binary_hash(path) for key, path in binaries.items()}, "workloads": []}
    for index, workload in enumerate(workloads):
        record = {"workload": workload, "pairs": []}
        results["workloads"].append(record)
        for pair in range(args.pairs):
            times = {}
            order = list(binaries)
            if pair % 2:
                order.reverse()
            for key in order:
                report = out / f"{index}-{pair}-{key}.json"
                with tempfile.TemporaryDirectory() as directory:
                    times[key], _ = guest_run(binaries[key], workload, Path(directory) / "cold.cache", report)
            record["pairs"].append({"order": order, "elapsedMs": times, "speedup": times["control"] / times["candidate"]})
            record["medianSpeedup"] = statistics.median(row["speedup"] for row in record["pairs"])
            save(out / "comparison.json", results)


if __name__ == "__main__":
    main()
