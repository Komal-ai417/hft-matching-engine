"""Build a performance baseline identity and compare two HFT measurements."""

import argparse
from collections import defaultdict
import hashlib
import json
import math
from pathlib import Path
import platform
import re
import shlex
from statistics import median
import subprocess


REPETITIONS = 5
NS = {"ns": 1, "us": 1e3, "ms": 1e6, "s": 1e9}
LIMITS = {"p50": 15, "p99.9": 25}
LATENCY = re.compile(
    r"^(.+?)\s+n=\s*(\d+)\s+p50=\s*([\d.]+)\s+p90=\s*[\d.]+"
    r"\s+p99=\s*([\d.]+)\s+p99\.9=\s*([\d.]+)\s+max=\s*([\d.]+)"
)


def identity(build):
    """Use the actual compiler and flags from CMake, excluding checkout paths."""
    model = re.search(r"^model name\s*:\s*(.+)$", Path("/proc/cpuinfo").read_text(), re.M)
    if not model:
        raise ValueError("cannot identify runner CPU")
    commands = json.loads((build / "compile_commands.json").read_text())
    targets = {}
    for source in ("benchmark_ob.cpp", "rdtsc_bench.cpp"):
        entry = next(row for row in commands if Path(row["file"]).name == source)
        compiler, *args = shlex.split(entry["command"])
        version = subprocess.check_output([compiler, "--version"], text=True).splitlines()[0]
        flags = [a for a in args if a.startswith("-") and a not in ("-o", "-c")
                 and not a.startswith(("-I", "-isystem"))]
        targets[source] = {
            "compiler": version,
            "flags": flags,
            "workload": hashlib.sha256(Path(entry["file"]).read_bytes()).hexdigest(),
        }
    return {"cpu": model[1].strip(), "arch": platform.machine(), "targets": targets}


def benchmarks(path):
    groups = defaultdict(dict)
    for entry in json.loads(path.read_text())["benchmarks"]:
        if entry.get("error_occurred"):
            raise ValueError(entry.get("error_message", "benchmark failed"))
        agg = entry.get("aggregate_name")
        if entry.get("run_type") != "aggregate" or agg not in ("mean", "stddev"):
            continue
        # run_name keeps every /argument and omits only the aggregate suffix.
        name = entry.get("run_name") or entry["name"].removesuffix("_" + agg)
        if entry["repetitions"] != REPETITIONS or agg in groups[name]:
            raise ValueError(f"unexpected repetitions or duplicate {name} {agg}")
        groups[name][agg] = entry["real_time"] * NS[entry["time_unit"]]
    if not groups or any(set(values) != {"mean", "stddev"} for values in groups.values()):
        raise ValueError("missing benchmark means or standard deviations")
    return groups


def latencies(path):
    samples = defaultdict(list)
    for line in path.read_text().splitlines():
        match = LATENCY.match(line.strip())
        if match:
            name, count, *values = match.groups()
            samples[name, int(count)].append(tuple(map(float, values)))
    if not samples or any(len(rows) != REPETITIONS for rows in samples.values()):
        raise ValueError("expected five RDTSC samples per scenario and operation count")
    # Keep the worst observed maximum visible, but never warn on a single spike.
    result = {}
    for key, rows in samples.items():
        p50, p99, p999, peaks = zip(*rows)
        result[key] = {"p50": median(p50), "p99": median(p99), "p99.9": median(p999), "max": max(peaks)}
    return result


def compare(base, current):
    env = json.loads((current / "identity.json").read_text())
    bench, latency = benchmarks(current / "bench.json"), latencies(current / "rdtsc.txt")
    print("# HFT performance report")
    print(f"Current {(current / 'revision.txt').read_text().strip()} on {env['cpu']}")
    print(f"{len(bench)} benchmark variants and {len(latency)} latency scenarios")
    try:
        previous = json.loads((base / "identity.json").read_text())
        if not isinstance(previous, dict):
            raise ValueError("invalid baseline identity")
        if previous != env:
            fields = sorted(k for k in env.keys() | previous.keys() if env.get(k) != previous.get(k))
            print("Comparison skipped. Incompatible baseline (" + ", ".join(fields) + ")")
            return
        old_bench, old_latency = benchmarks(base / "bench.json"), latencies(base / "rdtsc.txt")
        print(f"Baseline {(base / 'revision.txt').read_text().strip()} on {previous['cpu']}")
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"Comparison skipped. No usable baseline ({error})")
        return
    if bench.keys() != old_bench.keys() or latency.keys() != old_latency.keys():
        print("Comparison skipped. Different benchmark variants or RDTSC workloads.")
        return

    flagged = 0

    def row(label, before, after, threshold=None, note=""):
        nonlocal flagged
        if before <= 0:
            print(f"{label} has no positive baseline")
            return
        delta = (after / before - 1) * 100
        print(f"{label:<60} {before:>11.3f} {after:>11.3f} {delta:>+8.1f}% {note}")
        if threshold is not None and delta > threshold:
            print(f"::warning::Performance change in {label} {delta:+.1f}% (limit +{threshold}%)")
            flagged += 1

    print("\n## Mean ns/op with current 95% confidence interval")
    print(f"{'Benchmark':<60} {'Baseline':>11} {'Current':>11} {'Change':>9}")
    for name, values in sorted(bench.items()):
        # Two-sided Student's t critical value with four degrees of freedom.
        half_width = 2.776 * values["stddev"] / math.sqrt(REPETITIONS)
        row(name, old_bench[name]["mean"], values["mean"], 15, f"±{half_width:.3g} ns")

    print("\n## RDTSC ticks, median of five runs and worst observed max")
    for key, values in sorted(latency.items()):
        for metric, value in values.items():
            row(f"{key[0]} {metric}", old_latency[key][metric], value, LIMITS.get(metric))
    print(f"\n{flagged} performance warning(s). Thresholds are advisory.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    commands.add_parser("identity").add_argument("build", type=Path)
    report = commands.add_parser("compare")
    report.add_argument("base", type=Path)
    report.add_argument("current", type=Path)
    args = parser.parse_args()
    if args.action == "identity":
        print(json.dumps(identity(args.build), indent=2, sort_keys=True))
    else:
        compare(args.base, args.current)
