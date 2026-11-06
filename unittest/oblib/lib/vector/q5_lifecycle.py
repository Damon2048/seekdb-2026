#!/usr/bin/env python3
"""SQL CPU/GPU index and restart check on an isolated generated database."""
import argparse
import json
from pathlib import Path
import time
import uuid
import numpy as np
from q5_benchmark import Mysql, validate_ids


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--phase", choices=("before", "after"), required=True)
    p.add_argument("--state", required=True)
    p.add_argument("--mysql", default="mysql")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=2881)
    p.add_argument("--socket")
    p.add_argument("--user", default="root")
    p.add_argument("--cleanup-wait-seconds", type=int, default=20,
                   help="check server survival while asynchronous DROP cleanup runs")
    args = p.parse_args()
    state_path = Path(args.state)
    client = Mysql(args, str(state_path) + ".stderr")
    try:
        client.execute("SET ob_query_timeout=600000000; SET ob_trx_timeout=600000000")
        if args.phase == "before":
            if state_path.exists(): raise ValueError("state file already exists")
            rng = np.random.default_rng(20261105)
            vectors = rng.normal(0, 1, (1024, 32)).astype(np.float32)
            ids = [(i - 512) * 100003 + 17 for i in rng.permutation(len(vectors))]
            text = ["[" + ",".join(format(float(v), ".9g") for v in row) + "]" for row in vectors]
            database = "q5_lifecycle_" + uuid.uuid4().hex
            client.execute(f"CREATE DATABASE {database}; USE {database}")
            state = {"database": database, "ids": list(map(int, ids)), "query": text[0], "top1": int(ids[0]), "results": {}}
            for library in ("vsag", "cuvs"):
                table = "items_" + library
                client.execute(f"CREATE TABLE {table}(id BIGINT PRIMARY KEY,v VECTOR(32))")
                rows = ",".join(f"({key},'{vector}')" for key, vector in zip(ids, text))
                client.execute(f"INSERT INTO {table}(id,v) VALUES {rows}")
                client.execute(f"CREATE VECTOR INDEX idx ON {table}(v) WITH "
                    f"(distance=l2,type=hnsw,lib={library},m=16,ef_construction=200,ef_search=64)")
                for k in (10, 100):
                    result = validate_ids(client.execute(f"SELECT id FROM {table} ORDER BY "
                        f"l2_distance(v,'{state['query']}') APPROXIMATE LIMIT {k}"), k, set(ids))
                    if result[0] != int(ids[0]): raise ValueError("incorrect external top1 ID")
                    state["results"][f"{library}_{k}"] = result
            state_path.write_text(json.dumps(state, indent=2) + "\n")
            print("PASS CPU/GPU offline DDL, Top-10/100 integrity, non-contiguous negative IDs")
        else:
            state = json.loads(state_path.read_text())
            database = state["database"]
            if not database.startswith("q5_lifecycle_") or not database.replace("_", "").isalnum():
                raise ValueError("invalid lifecycle database")
            client.execute("USE " + database)
            for library in ("vsag", "cuvs"):
                for k in (10, 100):
                    result = validate_ids(client.execute(f"SELECT id FROM items_{library} ORDER BY "
                        f"l2_distance(v,'{state['query']}') APPROXIMATE LIMIT {k}"), k, set(state["ids"]))
                    if result != state["results"][f"{library}_{k}"]:
                        raise ValueError("restart changed index query results")
            # The immutable V3 GPU snapshot has no duplicate host vector
            # payload. A filtered/deleted-row fallback must recover the exact
            # FP32 dataset from CAGRA before building the CPU compatibility index.
            client.execute(f"DELETE FROM items_cuvs WHERE id={state['top1']}")
            legal = set(state["ids"]) - {state["top1"]}
            validate_ids(client.execute("SELECT id FROM items_cuvs ORDER BY "
                f"l2_distance(v,'{state['query']}') APPROXIMATE LIMIT 100"), 100, legal)
            new_id = 9000000000000001
            client.execute(f"INSERT INTO items_cuvs(id,v) VALUES({new_id},'{state['query']}')")
            result = validate_ids(client.execute("SELECT id FROM items_cuvs ORDER BY "
                f"l2_distance(v,'{state['query']}') APPROXIMATE LIMIT 10"), 10, legal | {new_id})
            if result[0] != new_id: raise ValueError("mutation lost the new exact nearest neighbor")
            client.execute("DROP DATABASE " + database)
            for _ in range(args.cleanup_wait_seconds):
                time.sleep(1)
                if client.execute("SELECT 1") != ["1"]:
                    raise ValueError("server failed during asynchronous index cleanup")
            state["restart_passed"] = True
            state["cleanup_wait_seconds"] = args.cleanup_wait_seconds
            state_path.write_text(json.dumps(state, indent=2) + "\n")
            print("PASS CPU/GPU restart, dataset recovery, mutations and asynchronous DROP cleanup")
    finally:
        client.close()


if __name__ == "__main__":
    main()
