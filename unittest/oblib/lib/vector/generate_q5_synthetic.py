#!/usr/bin/env python3
"""Independent FP32 stress data for Q5 testing; not Hidden250K."""
import argparse
import json
from pathlib import Path
import numpy as np


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True)
    parser.add_argument("--rows", type=int, default=250000)
    parser.add_argument("--queries", type=int, default=4096)
    parser.add_argument("--dim", type=int, default=256)
    parser.add_argument("--seed", type=int, default=20261105)
    parser.add_argument("--distribution", choices=("clustered", "gaussian"), default="clustered")
    parser.add_argument("--query-mode", choices=("near-base", "independent"), default="near-base")
    parser.add_argument("--extend-queries", type=int, default=0,
                        help="write an extended queries4096.raw without changing original IDs")
    parser.add_argument("--extension-seed", type=int, default=20261106)
    args = parser.parse_args()
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=False)
    rng = np.random.default_rng(args.seed)
    if args.distribution == "clustered":
        centers = rng.normal(0, 3, (128, args.dim)).astype(np.float32)
        assignment = rng.integers(0, len(centers), args.rows)
        base = centers[assignment] + rng.normal(0, 1, (args.rows, args.dim)).astype(np.float32)
    else:
        base = rng.normal(0, 1, (args.rows, args.dim)).astype(np.float32)
    if args.query_mode == "near-base":
        selected = rng.integers(0, args.rows, args.queries)
        queries = base[selected] + rng.normal(0, .05, (args.queries, args.dim)).astype(np.float32)
    else:
        queries = rng.normal(0, 1, (args.queries, args.dim)).astype(np.float32)
    ids = (rng.permutation(args.rows).astype(np.int64) - args.rows // 2) * 1000003 + 19
    base.astype("<f4").tofile(output / "base.raw")
    queries.astype("<f4").tofile(output / "queries.raw")
    np.savetxt(output / "ids.txt", ids, fmt="%d")
    if args.extend_queries:
        if args.extend_queries < args.queries:
            raise ValueError("extended query count cannot be smaller than original query count")
        extension = np.random.default_rng(args.extension_seed)
        count = args.extend_queries - args.queries
        if args.query_mode == "near-base":
            extra = base[extension.integers(0, len(base), count)] + extension.normal(
                0, .05, (count, args.dim)).astype(np.float32)
        else:
            extra = extension.normal(0, 1, (count, args.dim)).astype(np.float32)
        np.concatenate((queries, extra)).astype("<f4").tofile(output / "queries4096.raw")
    (output / "generation.json").write_text(json.dumps({**vars(args), "numpy": np.__version__,
        "note": "Independent synthetic data, unrelated to private contest input"}, indent=2) + "\n")


if __name__ == "__main__":
    main()
