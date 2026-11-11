#!/usr/bin/env python3
"""Local end-to-end benchmark with an independent math.dist TopK oracle.

This reports measurements, not an official score. Driver memory/oracle work is
outside the database process. Formal cgroup accounting remains platform-owned.
"""
import argparse
import heapq
import json
import math
from pathlib import Path
import random
import struct
import tempfile
import time
from regression import Client


def float32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


def counters(pid):
    result = {}
    for filename, names in [("status", {"VmHWM"}), ("io", {"read_bytes", "write_bytes"})]:
        for line in Path(f"/proc/{pid}/{filename}").read_text().splitlines():
            key, _, value = line.partition(":")
            if key in names:
                result[key] = int(value.split()[0]) * (1024 if filename == "status" else 1)
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--rows", default=10000, type=int)
    parser.add_argument("--dimensions", default=128, type=int)
    parser.add_argument("--queries", default=1000, type=int)
    parser.add_argument("--seed", default=20261111, type=int)
    parser.add_argument("--mode", choices=["exact", "ann"], default="exact")
    parser.add_argument("--cache-bytes", default=4194304, type=int)
    parser.add_argument("--distribution", choices=["uniform", "clustered"], default="uniform")
    parser.add_argument("--disable-search-cache", action="store_true")
    args = parser.parse_args()
    rng = random.Random(args.seed)
    centers = [[rng.uniform(-10, 10) for _ in range(args.dimensions)] for _ in range(16)]
    vectors = []
    for index in range(args.rows):
        vector = [rng.uniform(-1, 1) if args.distribution == "uniform" else centers[index % 16][j] + rng.gauss(0, .2) for j in range(args.dimensions)]
        vectors.append([float32(value) for value in vector])
    requests = []
    for index in range(args.queries):
        vector = [float32(rng.uniform(-1, 1) if args.distribution == "uniform" else centers[index % 16][j] + rng.gauss(0, .2)) for j in range(args.dimensions)]
        category = index % 4 if index % 2 else None
        expected = heapq.nsmallest(10, ((math.dist(stored, vector), key) for key, stored in enumerate(vectors) if category is None or key % 4 == category))
        where = "" if category is None else f" WHERE category='c{category}'"
        requests.append((f"SELECT id,L2_DISTANCE(v,'{json.dumps(vector)}') AS d FROM b{where} ORDER BY d LIMIT 10;", expected, category, vector))
    with tempfile.TemporaryDirectory(prefix="mvdb-benchmark-") as directory:
        environment = {"MVDB_DISABLE_SEARCH_CACHE": "1"} if args.disable_search_cache else None
        db = Client(args.binary.resolve(), directory, cache=args.cache_bytes, env=environment)
        db.sql(f"CREATE TABLE b(id BIGINT PRIMARY KEY,category VARCHAR(2),v VECTOR({args.dimensions}));")
        write_time = 0.0
        for start in range(0, args.rows, 100):
            sql = "INSERT INTO b VALUES" + ",".join(f"({key},'c{key%4}','{json.dumps(vectors[key])}')" for key in range(start, min(start+100, args.rows))) + ";"
            before = time.perf_counter(); db.sql(sql); write_time += time.perf_counter() - before
        write_counters = counters(db.proc.pid)
        before = time.perf_counter(); db.sql("CREATE VECTOR INDEX bi ON b(v);"); build_time = time.perf_counter() - before
        query_time = 0.0
        recalls = {"unfiltered": [], "filtered": []}
        for sql, expected, category, query in requests:
            before = time.perf_counter(); result = db.sql(sql, mode=args.mode); query_time += time.perf_counter() - before
            actual = result["rows"]
            assert len(actual) == len(expected) and len({row[0] for row in actual}) == len(actual)
            for key, distance in actual:
                assert 0 <= key < args.rows and (category is None or key % 4 == category)
                assert math.isfinite(distance) and math.isclose(distance, math.dist(vectors[key], query), rel_tol=1e-5, abs_tol=1e-5)
            wanted = {key for _, key in expected}
            recall = len(wanted.intersection(row[0] for row in actual)) / len(wanted) if wanted else 1.0
            recalls["unfiltered" if category is None else "filtered"].append(recall)
            if args.mode == "exact":
                assert [row[0] for row in actual] == [key for _, key in expected]
            expected_distance = {key: distance for distance, key in expected}
            for key, distance in actual:
                if key in expected_distance:
                    assert math.isclose(distance, expected_distance[key], rel_tol=1e-5, abs_tol=1e-5)
        measured = counters(db.proc.pid)
        db.close()
        # Reopen independently and verify acknowledged writes survived.
        db = Client(args.binary.resolve(), directory, cache=args.cache_bytes)
        for start in range(0, args.rows, 100):
            db.rows(f"SELECT id,category,v FROM b WHERE id>={start} AND id<{start+100} ORDER BY id;",
                    [[key, f"c{key%4}", vectors[key]] for key in range(start, min(start+100, args.rows))])
        db.close()
        averages = {key: sum(values) / len(values) if values else None for key, values in recalls.items()}
        assert all(value is None or value >= .95 for value in averages.values())
        print(json.dumps({"rows": args.rows, "dimensions": args.dimensions, "queries": args.queries,
              "seed": args.seed, "distribution": args.distribution, "mode": args.mode,
              "cache_bytes": args.cache_bytes, "write_request_seconds": write_time,
              "search_cache_enabled": not args.disable_search_cache,
              "index_build_seconds": build_time, "query_request_seconds": query_time,
              "write_process_counters": write_counters, "query_process_counters": measured,
              "recall_at_10": averages, "restart_verified": True,
              "measurement_scope": "local request latency and process counters; not formal cgroup B/M"}, indent=2))


if __name__ == "__main__":
    main()
