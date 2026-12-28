"""Evaluate an offline ranker's suggested pattern on repeatable full-system milestones."""
import argparse
import hashlib
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

from dispatch.package_snapshot import copy_packages

ROOT = Path(__file__).resolve().parents[2]
HERE = ROOT / "scripts/ace"


def save(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n")


def binary_hash(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def build(directory, patterns):
    directory.mkdir()
    directory = copy_packages(ROOT, directory)
    shutil.copytree(HERE, directory / "scripts/ace")
    scripts = directory / "scripts/ace"
    (scripts / "patterns.ace").write_text(patterns)
    subprocess.run([sys.executable, scripts / "generate.py"], check=True)
    for harness in ("run-differential.sh", "run-boundaries.sh", "run-planner.sh"):
        subprocess.run(["sh", scripts / harness], cwd=directory, check=True)
    subprocess.run(["swift", "build", "-c", "release", "--product", "arm64viz"],
                   cwd=directory, check=True)
    bindir = subprocess.check_output(["swift", "build", "-c", "release", "--show-bin-path"],
                                     cwd=directory, text=True).strip()
    for binary in (Path(bindir) / "arm64viz", directory / ".build/out/Products/Release/arm64viz"):
        if binary.is_file():
            return binary
    raise RuntimeError(f"release build succeeded but no CLI was found in {bindir}")


def replace_token(dictionary, token, proposal):
    rows = dictionary.splitlines()
    for i, row in enumerate(rows):
        fields = row.partition("#")[0].split()
        if fields and fields[0] == str(token):
            if fields[1] == "CONST" or token in (1, 34) or any(
                    kind in fields for kind in ("ADRP", "BCOND")):
                raise ValueError("choose an ordinary token as the replacement slot")
            rows[i] = f"{token} {proposal}"
            return "\n".join(rows) + "\n"
    raise ValueError(f"unknown replacement token {token}")


def guest_run(binary, workload, cache, report):
    env = dict(os.environ, PINECONE_ACE_CACHE=str(cache))
    with tempfile.TemporaryDirectory(dir=cache.parent) as scratch:
        args = list(workload["args"])
        for i, arg in enumerate(args):
            if arg in ("--disk", "--secondary-disk"):
                source = (ROOT / args[i + 1]).resolve(strict=True)
                target = Path(scratch) / f"disk-{i}.raw"
                clone = ["cp", "-c"] if sys.platform == "darwin" else ["cp", "--reflink=auto", "--sparse=always"]
                subprocess.run([*clone, source, target], check=True)
                args[i + 1] = str(target)
        marker = workload["milestone"]
        cmd = [binary, *args, "--stop-on-uart-output", marker]
        with report.open("w") as out:
            subprocess.run(cmd, stdout=out, env=env, cwd=ROOT, check=True,
                           timeout=workload["timeoutSeconds"])
    data = json.loads(report.read_text())
    duration = data.get("wallClockElapsedMilliseconds", 0)
    if data.get("error") or data.get("stopReason") != f"uartOutputContains({marker})" or duration <= 0:
        raise RuntimeError(f"milestone was not reached; inspect {report}")
    ace = data["backendPerformance"].get("ace")
    if not ace or not ace["blockVisits"]:
        raise RuntimeError(f"no ACE block visits recorded in {report}")
    tokens = Counter(ace.get("tokenExecutions") or {})
    for stats in (data.get("secondaryACEStatistics") or {}).values():
        tokens.update(stats.get("tokenExecutions") or {})
    return duration, tokens


def select(args):
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    workloads = json.loads(args.workloads.read_text())
    if not workloads or args.pairs < 3 or args.limit < 1 or not 0 < args.margin < 1:
        raise ValueError("provide workloads, at least three pairs, positive limit and 0 < margin < 1")
    for workload in workloads:
        if workload["args"][:1] != ["run-linux-trace"]:
            raise ValueError("a workload must use the full-system trace CLI")
        if not workload["milestone"] or not workload["timeoutSeconds"] > 0:
            raise ValueError("a positive timeout and a UART milestone are required")
        if any(a.startswith("--writeback") for a in workload["args"]):
            raise ValueError("workloads must use disposable cloned disks")
    dictionary = (HERE / "patterns.ace").read_text()
    slot = args.slot
    if args.append:
        slot = 1 + max(int(line.split()[0]) for line in dictionary.splitlines()
                       if line.partition("#")[0].strip())
        if slot > 127:
            raise ValueError("no free ACE token counters")
    proposals = [line.partition("#")[0].split()[1:] for line in
                 args.proposals.read_text().splitlines() if line.partition("#")[0].strip()]
    if not proposals:
        raise ValueError("the ranker proposed no patterns")
    save(output / "setup.json", dict(workloads=workloads, pairs=args.pairs, margin=args.margin,
         host=platform.platform(), compiler=subprocess.check_output(["swift", "--version"], text=True),
         sourceDictionary=hashlib.sha256(dictionary.encode()).hexdigest(), slot=slot, append=args.append))
    best = None
    with tempfile.TemporaryDirectory() as tmp:
        scratch = Path(tmp)
        current = build(scratch / "current", dictionary)
        for index, kinds in enumerate(proposals[:args.limit]):
            proposal = " ".join(kinds)
            if args.append:
                candidate = dictionary.rstrip("\n") + f"\n{slot} {proposal}\n"
            else:
                candidate = replace_token(dictionary, slot, proposal)
            trial = output / f"candidate-{index + 1}"
            trial.mkdir()
            (trial / "patterns.ace").write_text(candidate)
            new = build(scratch / f"candidate-{index}", candidate)
            save(trial / "binaries.json", dict(current=binary_hash(current), candidate=binary_hash(new)))
            gains = []
            eligible = True
            used = False
            for wi, workload in enumerate(workloads):
                for warm in (False, True):
                    ratios = []
                    for pair in range(args.pairs):
                        order = ["current", "candidate"]
                        if pair % 2:
                            order.reverse()
                        times = {}
                        for mode in order:
                            binary = new if mode == "candidate" else current
                            key = f"{wi}-{'warm' if warm else 'cold'}-{pair}-{mode}"
                            cache = scratch / f"{index}-{key}.cache"
                            if warm:
                                guest_run(binary, workload, cache, trial / f"{key}-prime.json")
                                if not cache.is_file() or cache.stat().st_size <= 18:
                                    raise RuntimeError(f"warm run has no saved plans: {key}")
                            times[mode], tokens = guest_run(binary, workload, cache,
                                                          trial / f"{key}.json")
                            if mode == "candidate":
                                used |= tokens.get(str(slot), 0) > 0
                        ratios.append(times["current"] / times["candidate"])
                    gain = statistics.median(ratios)
                    gains.append(gain)
                    eligible &= gain >= 1 - args.margin
            score = statistics.geometric_mean(gains)
            eligible &= used and score > 1 + args.margin
            save(trial / "decision.json", dict(selectedForConsideration=eligible, observed=used,
                                               medianSpeedups=gains, geometricMean=score))
            if eligible and (best is None or score > best[0]):
                best = score, candidate
    (output / "selected.ace").write_text(best[1] if best else dictionary)
    save(output / "decision.json", dict(promoted=bool(best), speedup=best[0] if best else None))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--proposals", type=Path, required=True, help="rank --suggest output")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--append", action="store_true", help="test each proposal at the next free ID")
    mode.add_argument("--slot", type=int, help="replace one ordinary dictionary entry")
    parser.add_argument("--workloads", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="new directory for evidence and selected.ace")
    parser.add_argument("--pairs", type=int, default=3)
    parser.add_argument("--limit", type=int, default=1)
    parser.add_argument("--margin", type=float, default=0.02)
    select(parser.parse_args())
