#!/usr/bin/env python3
"""GPU-only bridge diagnostic; excludes SQL/DDL and is not a contest score."""
import argparse
import concurrent.futures
import ctypes as c
import json
import os
from pathlib import Path
import threading
import time
import numpy as np
from q5_benchmark import ResourceSampler


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--library", required=True)
    p.add_argument("--base", required=True)
    p.add_argument("--queries", required=True)
    p.add_argument("--dim", required=True, type=int)
    p.add_argument("--dataset", help="prepared dataset directory, for external-ID Recall checks")
    p.add_argument("--output", required=True)
    p.add_argument("--nq", type=int, default=4096)
    p.add_argument("--vram-path")
    args = p.parse_args()
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=False)
    api = c.CDLL(str(Path(args.library).resolve()))
    fp = c.POINTER(c.c_float)
    api.seekdb_cuvs_build.argtypes = [fp, c.c_long, c.c_long]
    api.seekdb_cuvs_build.restype = c.c_void_p
    api.seekdb_cuvs_free.argtypes = [c.c_void_p]
    api.seekdb_cuvs_search.argtypes = [c.c_void_p, fp, c.c_long, c.c_long, c.POINTER(c.c_uint), fp]
    api.seekdb_cuvs_serialize.argtypes = [c.c_void_p, c.c_char_p]
    api.seekdb_cuvs_deserialize.argtypes = [c.c_char_p, c.c_long, c.c_long]
    api.seekdb_cuvs_deserialize.restype = c.c_void_p
    base = np.memmap(args.base, dtype="<f4", mode="r").reshape(-1, args.dim)
    queries = np.memmap(args.queries, dtype="<f4", mode="r").reshape(-1, args.dim)[:args.nq]
    truth = ids = None
    if args.dataset:
        data = Path(args.dataset)
        truth = [json.loads(line)["truth"] for line in (data / "queries.jsonl").read_text().splitlines()][:len(queries)]
        ids = np.array(json.loads((data / "ids.json").read_text()), dtype=np.int64)
    result = {"library": str(Path(args.library).resolve()), "rows": len(base), "dim": args.dim,
              "nq": len(queries), "note": "Bridge-only diagnostic; not end-to-end DDL or official score"}

    def work():
        start = time.perf_counter()
        handle = api.seekdb_cuvs_build(base.ctypes.data_as(fp), len(base), args.dim)
        if not handle: raise RuntimeError("GPU build failed")
        result["build_seconds"] = time.perf_counter() - start
        try:
            start = time.perf_counter()
            path = str((output / "index.bin").resolve()).encode()
            if api.seekdb_cuvs_serialize(handle, path): raise RuntimeError("serialize failed")
            result["serialize_seconds"] = time.perf_counter() - start
            api.seekdb_cuvs_free(handle)
            handle = None
            start = time.perf_counter()
            handle = api.seekdb_cuvs_deserialize(path, len(base), args.dim)
            if not handle: raise RuntimeError("deserialize failed")
            result["deserialize_seconds"] = time.perf_counter() - start
            result["groups"] = {}
            for k in (10, 100):
                offsets = np.empty(k, dtype=np.uint32)
                distances = np.empty(k, dtype=np.float32)
                hits, latencies = 0, []
                for number, query in enumerate(queries):
                    start = time.perf_counter()
                    rc = api.seekdb_cuvs_search(handle, query.ctypes.data_as(fp), 1, k,
                        offsets.ctypes.data_as(c.POINTER(c.c_uint)), distances.ctypes.data_as(fp))
                    latencies.append(time.perf_counter() - start)
                    if rc or np.any(offsets >= len(base)) or len(set(map(int, offsets))) != k:
                        raise RuntimeError("GPU result integrity failed")
                    if truth is not None:
                        hits += len(set(map(int, ids[offsets])) & set(truth[number][:k]))
                result["groups"][str(k)] = {"qps": len(queries) / sum(latencies),
                    "p95_seconds": float(np.quantile(latencies, .95)),
                    "recall": hits / (len(queries) * k) if truth else None}
        finally:
            api.seekdb_cuvs_free(handle)

    threading.stack_size(32 * 1024 * 1024)
    with ResourceSampler(os.getpid(), args.vram_path) as resources:
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            pool.submit(work).result()
    result["sampled_host_peak_bytes"] = resources.host_peak
    result["sampled_vram_peak_bytes"] = resources.vram_peak
    (output / "measurement.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
