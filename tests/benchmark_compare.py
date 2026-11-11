#!/usr/bin/env python3
"""Repeat same-binary cache-off/cache-on comparisons; preserve every round."""
import argparse
import hashlib
import json
from pathlib import Path
import statistics
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--rounds", default=3, type=int)
    parser.add_argument("--seed", default=20261111, type=int)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    rounds = {"cache_off": [], "cache_on": []}
    benchmark = Path(__file__).with_name("benchmark.py")
    for index in range(args.rounds):
        for label in rounds:
            command = [sys.executable, str(benchmark), "--binary", str(args.binary.resolve()), "--seed", str(args.seed)]
            if label == "cache_off":
                command.append("--disable-search-cache")
            data = json.loads(subprocess.check_output(command, text=True))
            rounds[label].append(data)
            (args.output / f"{label}-{index+1}.json").write_text(json.dumps(data, indent=2) + "\n")
    medians = {label: {field: statistics.median(item[field] for item in values)
               for field in ("write_request_seconds", "index_build_seconds", "query_request_seconds")}
               for label, values in rounds.items()}
    report = {"binary_sha256": hashlib.sha256(args.binary.read_bytes()).hexdigest(),
              "rounds": args.rounds, "seed": args.seed,
              "scope": "local request latency and process counters, not official cgroup T/B/M",
              "medians": medians,
              "query_speedup": medians["cache_off"]["query_request_seconds"] / medians["cache_on"]["query_request_seconds"],
              "all_recall_groups_equal_one": all(record["recall_at_10"] == {"unfiltered": 1.0, "filtered": 1.0}
                                                 for values in rounds.values() for record in values),
              "all_restarts_verified": all(record["restart_verified"] for values in rounds.values() for record in values)}
    (args.output / "summary.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
