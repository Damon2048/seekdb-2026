#!/usr/bin/env python3
"""Reproducible Q5 offline-DDL/individual-SQL benchmark (not the official grader)."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import subprocess
import threading
import time
import uuid

BASELINE = "634888d9b037153fa143d2c913ba4b25503e1d62"
ROOT = next((p for p in Path(__file__).resolve().parents if (p / "src/oblib").is_dir()), Path.cwd())
INDEX_SQL = ("CREATE VECTOR INDEX idx_items ON items(v) WITH "
             "(distance=l2,type=hnsw,lib={library},m=16,ef_construction=200,ef_search=64)")


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def write_json(path, value):
    Path(path).write_text(json.dumps(value, indent=2, sort_keys=True) + "\n")


def prepare(args):
    import numpy as np
    if args.dim <= 0:
        raise ValueError("dimension must be positive")
    output = Path(args.output).resolve()
    output.mkdir(parents=True, exist_ok=False)

    def matrix(path):
        if args.format == "raw":
            data = np.memmap(path, dtype="<f4", mode="r")
            if data.size % args.dim:
                raise ValueError("raw matrix size is not divisible by dimension")
            return data.reshape(-1, args.dim)
        words = np.fromfile(path, dtype="<i4")
        if words.size % (args.dim + 1):
            raise ValueError("invalid fvecs size")
        words = words.reshape(-1, args.dim + 1)
        if not np.all(words[:, 0] == args.dim):
            raise ValueError("inconsistent fvecs dimensions")
        return words[:, 1:].copy().view("<f4")

    base, queries = matrix(args.base), matrix(args.queries)
    if not np.isfinite(base).all() or not np.isfinite(queries).all():
        raise ValueError("only finite FP32 input is supported by this benchmark")
    ids = np.loadtxt(args.ids, dtype=np.int64, ndmin=1) if args.ids else np.arange(len(base), dtype=np.int64)
    if len(ids) != len(base) or len(set(map(int, ids))) != len(ids):
        raise ValueError("IDs must be unique and match the number of base vectors")
    if len(base) < 100 or not len(queries):
        raise ValueError("at least 100 base rows and one query are required")
    topk = 100
    if args.truth:
        words = np.fromfile(args.truth, dtype="<i4")
        if words.size == 0 or words[0] < topk:
            raise ValueError("ivecs truth must contain at least 100 neighbors")
        width = int(words[0])
        words = words.reshape(-1, width + 1)
        if len(words) < len(queries) or not np.all(words[:, 0] == width):
            raise ValueError("inconsistent ivecs truth shape")
        truth = words[:len(queries), 1:topk + 1]
        if np.any(truth < 0) or np.any(truth >= len(base)):
            raise ValueError("ivecs truth must use zero-based row offsets")
    else:
        # Compute outside all timed regions. Float64 reduces cancellation when
        # computing expanded L2. Ties are ordered by input row offset.
        base64 = base.astype(np.float64)
        norms = np.einsum("ij,ij->i", base64, base64)
        truth = np.empty((len(queries), topk), dtype=np.int64)
        for start in range(0, len(queries), 16):
            q = queries[start:start + 16].astype(np.float64)
            distances = np.einsum("ij,ij->i", q, q)[:, None] + norms[None, :] - 2 * q @ base64.T
            for row, distance in enumerate(distances):
                threshold = np.partition(distance, topk - 1)[topk - 1]
                selected = np.flatnonzero(distance <= threshold)
                order = np.lexsort((selected, distance[selected]))[:topk]
                truth[start + row] = selected[order]
    # Nine significant decimal digits round-trip finite float32 values.
    with (output / "base.tsv").open("w") as data:
        for key, vector in zip(ids, base):
            data.write(str(int(key)) + "\t[" + ",".join(format(float(v), ".9g") for v in vector) + "]\n")
    with (output / "queries.jsonl").open("w") as data:
        for vector, neighbors in zip(queries, truth):
            data.write(json.dumps({"vector": "[" + ",".join(format(float(v), ".9g") for v in vector) + "]",
                                   "truth": [int(ids[int(i)]) for i in neighbors]}) + "\n")
    write_json(output / "ids.json", list(map(int, ids)))
    write_json(output / "manifest.json", {
        "name": args.name, "rows": len(base), "dim": args.dim, "nq": len(queries),
        "format": "float32/l2", "source_base_sha256": sha256(args.base),
        "source_queries_sha256": sha256(args.queries),
        "base_tsv_sha256": sha256(output / "base.tsv"),
        "queries_sha256": sha256(output / "queries.jsonl"),
        "ids_sha256": sha256(output / "ids.json")})


class Mysql:
    """One persistent mysql connection; each request ends with a unique marker.

    The marker adds one trivial SQL round trip per measured request. Reported
    times include it equally for CPU, baseline GPU and candidate GPU.
    """
    def __init__(self, args, error_path):
        command = [args.mysql, "--batch", "--raw", "--skip-column-names", "--unbuffered",
                   "--local-infile=1", "--connect-timeout=10", "--user=" + args.user]
        command += (["--protocol=SOCKET", "--socket=" + args.socket] if args.socket else
                    ["--protocol=TCP", "--host=" + args.host, "--port=" + str(args.port)])
        self.error = open(error_path, "w+")
        self.process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=self.error, text=True, bufsize=1)

    def execute(self, sql):
        marker = "q5_end_" + uuid.uuid4().hex
        self.process.stdin.write(sql + ";\nSELECT '" + marker + "';\n")
        self.process.stdin.flush()
        rows = []
        while True:
            line = self.process.stdout.readline()
            if not line:
                self.error.flush()
                self.error.seek(0)
                raise RuntimeError("mysql exited before request completed: " + self.error.read())
            line = line.rstrip("\n")
            if line == marker:
                return rows
            rows.append(line)

    def close(self):
        try:
            self.process.stdin.close()
        except BrokenPipeError:
            pass
        try:
            self.process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.process.terminate()
            self.process.wait(timeout=10)
        self.error.close()


def validate_ids(rows, k, legal_ids):
    ids = list(map(int, rows))
    if len(ids) != k or len(set(ids)) != k or any(key not in legal_ids for key in ids):
        raise ValueError(f"result_integrity: expected {k} unique valid IDs, got {ids}")
    return ids


class ResourceSampler:
    def __init__(self, pid, vram_path):
        self.pid, self.vram_path = pid, vram_path
        self.host_peak = self.vram_peak = None
        self.error = None
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.sample, daemon=True)

    def sample(self):
        try:
            while not self.stop.is_set():
                if self.pid:
                    status = Path(f"/proc/{self.pid}/status").read_text()
                    rss = int(re.search(r"^VmRSS:\s+(\d+)", status, re.M)[1]) * 1024
                    self.host_peak = max(self.host_peak or 0, rss)
                if self.vram_path:
                    used = int(Path(self.vram_path).read_text())
                    self.vram_peak = max(self.vram_peak or 0, used)
                self.stop.wait(0.02)
        except Exception as error:
            self.error = error

    def __enter__(self):
        if self.pid and not Path(f"/proc/{self.pid}/status").is_file():
            raise ValueError("server PID does not exist")
        if self.vram_path:
            int(Path(self.vram_path).read_text())
        self.thread.start()
        return self

    def __exit__(self, *unused):
        self.stop.set()
        self.thread.join()
        if self.error:
            raise RuntimeError("resource sampling failed") from self.error


def run(args):
    data = Path(args.dataset).resolve()
    source_root = Path(args.source_root).resolve() if args.source_root else ROOT
    output = Path(args.output).resolve()
    if output.exists():
        raise ValueError("output already exists; preserve previous measurement evidence")
    output.mkdir(parents=True)
    manifest = json.loads((data / "manifest.json").read_text())
    for name, key in (("base.tsv", "base_tsv_sha256"), ("queries.jsonl", "queries_sha256"), ("ids.json", "ids_sha256")):
        if sha256(data / name) != manifest[key]:
            raise ValueError("dataset checksum mismatch: " + name)
    probes = [json.loads(line) for line in (data / "queries.jsonl").read_text().splitlines()]
    legal = set(json.loads((data / "ids.json").read_text()))
    database = "q5_bench_" + uuid.uuid4().hex
    source_files = ["tools/hipvs_bridge/seekdb_cuvs_bridge.c", "tools/hipvs_bridge/seekdb_cuvs_bridge.h",
                    "tools/hipvs_bridge/build.sh",
                    "src/oblib/lib/vector/ob_vsag_adaptor.cpp", "src/oblib/lib/vector/cuvs_worker.h"]
    source_hashes = {p: sha256(source_root / p) for p in source_files if (source_root / p).is_file()}
    result = {"label": args.label, "library": args.library, "dataset": manifest,
              "commit": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=source_root, text=True).strip(),
              "dirty": bool(subprocess.check_output(["git", "status", "--porcelain"], cwd=source_root)),
              "source_sha256": source_hashes, "database": database,
              "timing": "persistent mysql; includes one sentinel SELECT per request",
              "groups": {}, "complete": False}
    client = Mysql(args, output / "mysql.stderr")
    try:
        client.execute("SET ob_query_timeout=600000000; SET ob_trx_timeout=600000000")
        client.execute(f"CREATE DATABASE {database}; USE {database}")
        client.execute(f"CREATE TABLE items(id BIGINT PRIMARY KEY, v VECTOR({manifest['dim']}))")
        path = str(data / "base.tsv").replace("\\", "\\\\").replace("'", "''")
        client.execute(f"LOAD DATA LOCAL INFILE '{path}' INTO TABLE items "
                       "FIELDS TERMINATED BY '\\t' LINES TERMINATED BY '\\n' (id,v)")
        if client.execute("SELECT COUNT(*) FROM items") != [str(manifest["rows"])]:
            raise ValueError("imported row count mismatch")

        def query(probe, k):
            return f"SELECT id FROM items ORDER BY l2_distance(v,'{probe['vector']}') APPROXIMATE LIMIT {k}"

        # No pre-existing graph/index/cache: a new table/database was imported
        # without a vector index. DDL, persistence, reload and first SQL count.
        with ResourceSampler(args.pid, args.vram_path) as resources:
            start = time.perf_counter()
            client.execute(INDEX_SQL.format(library=args.library))
            ddl_done = time.perf_counter()
            rows = client.execute(query(probes[0], 10))
            first_done = time.perf_counter()
            validate_ids(rows, 10, legal)
            result["build_seconds"] = first_done - start
            result["ddl_seconds"] = ddl_done - start
            result["first_query_seconds"] = first_done - ddl_done
            with (output / "results.jsonl").open("w") as predictions:
                for k in (10, 100):
                    latencies, hits = [], 0
                    group_start = time.perf_counter()
                    for number, probe in enumerate(probes):
                        begin = time.perf_counter()
                        ids = validate_ids(client.execute(query(probe, k)), k, legal)
                        latencies.append(time.perf_counter() - begin)
                        hits += len(set(ids) & set(probe["truth"][:k]))
                        predictions.write(json.dumps({"query": number, "k": k, "ids": ids}) + "\n")
                    elapsed = time.perf_counter() - group_start
                    result["groups"][str(k)] = {
                        "nq": len(probes), "seconds": elapsed, "qps": len(probes) / elapsed,
                        "p95_seconds": sorted(latencies)[math.ceil(len(latencies) * 0.95) - 1],
                        "recall": hits / (len(probes) * k), "integrity": True}
            result["sampled_host_peak_bytes"] = resources.host_peak
            result["sampled_vram_peak_bytes"] = resources.vram_peak
        result["results_sha256"] = sha256(output / "results.jsonl")
        result["complete"] = True
    finally:
        try:
            if not args.keep:
                client.execute("DROP DATABASE " + database)
        finally:
            client.close()
            write_json(output / "measurement.json", result)
    print(json.dumps(result, indent=2))


def speed_and_gates(baseline, candidate, hidden=False):
    if not baseline["complete"] or not candidate["complete"]:
        raise ValueError("incomplete measurements")
    if baseline["dataset"] != candidate["dataset"]:
        raise ValueError("baseline and candidate datasets differ")
    ratios, gates = [], []
    for k, minimum in (("10", 0.90 if hidden else 0.95), ("100", 0.85 if hidden else 0.95)):
        b, c = baseline["groups"][k], candidate["groups"][k]
        if b["nq"] != 4096 or c["nq"] != 4096:
            gates.append("nq_is_not_4096")
        if not c["integrity"]:
            gates.append("result_integrity")
        if c["recall"] < minimum:
            gates.append("recall@" + k + "_minimum")
        if c["recall"] + 1e-12 < b["recall"] - 0.005:
            gates.append("recall@" + k + "_baseline_delta")
        ratios.append(c["qps"] / b["qps"])
    query = math.sqrt(ratios[0] * ratios[1])
    if query < 0.90:
        gates.append("query_regression")
    b, c = baseline.get("sampled_vram_peak_bytes"), candidate.get("sampled_vram_peak_bytes")
    if b is not None and c is not None:
        if c > 1.25 * b: gates.append("relative_vram_limit")
        if c > 45 * 1024**3: gates.append("physical_vram_limit")
    if (candidate.get("sampled_host_peak_bytes") or 0) > 96 * 1024**3:
        gates.append("host_memory_limit")
    return {"build_speedup": baseline["build_seconds"] / candidate["build_seconds"],
            "query_speedup": query, "measured_gate_failures": sorted(set(gates))}


def compare(args):
    pairs = []
    for name, weight, baseline, candidate, hidden in (
            ("SIFT250K", .4, args.sift_baseline, args.sift_candidate, False),
            ("Hidden250K", .6, args.hidden_baseline, args.hidden_candidate, True)):
        b, c = (json.loads(Path(p).read_text()) for p in (baseline, candidate))
        if b["commit"] != BASELINE or b["dirty"]:
            raise ValueError("baseline must be the unmodified frozen V5 commit")
        if b["library"] != "cuvs" or c["library"] != "cuvs":
            raise ValueError("score comparison requires GPU baseline and GPU candidate")
        pairs.append({"name": b["dataset"].get("name", name), "reference_slot": name,
                      "weight": weight, **speed_and_gates(b, c, hidden)})
    build = math.prod(p["build_speedup"] ** p["weight"] for p in pairs)
    query = math.prod(p["query_speedup"] ** p["weight"] for p in pairs)
    failures = [p["name"] + ":" + g for p in pairs for g in p["measured_gate_failures"]]
    summary = {"pairs": pairs, "build_speedup": build, "query_speedup": query,
               "measured_gate_failures": failures,
               "conditional_performance_points": {
                   "build": 14 * min(1, max(0, math.log(build) / math.log(3))),
                   "query": 2 * min(1, max(0, math.log(query) / math.log(1.5)))},
               "official_score": None,
               "note": "Local estimates only; dataset names identify any public/synthetic surrogate. GPU profiler, ancestry, complete resource gates and stability must be verified separately."}
    write_json(args.output, summary)
    print(json.dumps(summary, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    p = commands.add_parser("prepare")
    for name in ("base", "queries", "output", "name"):
        p.add_argument("--" + name, required=True)
    p.add_argument("--dim", type=int, required=True)
    p.add_argument("--format", choices=("raw", "fvecs"), default="fvecs")
    p.add_argument("--truth", help="ivecs ground truth using zero-based row offsets")
    p.add_argument("--ids", help="one unique int64 ID per base row; defaults to row offsets")
    p.set_defaults(action=prepare)
    p = commands.add_parser("run")
    for name in ("dataset", "output", "label", "mysql"):
        p.add_argument("--" + name, required=True)
    p.add_argument("--library", choices=("cuvs", "vsag"), required=True)
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=2881)
    p.add_argument("--user", default="root")
    p.add_argument("--socket")
    p.add_argument("--source-root", help="source checkout corresponding to the running server binary")
    p.add_argument("--pid", type=int, help="server PID, for 20 ms RSS sampling")
    p.add_argument("--vram-path", help="exclusive AMD GPU mem_info_vram_used sysfs path")
    p.add_argument("--keep", action="store_true", help="keep this run's isolated database for restart checks")
    p.set_defaults(action=run)
    p = commands.add_parser("compare")
    for name in ("sift-baseline", "sift-candidate", "hidden-baseline", "hidden-candidate", "output"):
        p.add_argument("--" + name, required=True)
    p.set_defaults(action=compare)
    args = parser.parse_args()
    args.action(args)


if __name__ == "__main__":
    main()
