# Q0 validation — 2026-11-11

Tested release binary SHA256:
`908838815ec0399ae5c86e13b9a23e0d7b96d2cadb72173f6cc1e900dd99afa8`.
Source file hashes, compiler and host details are in
[validation/environment.json](validation/environment.json).

## Correctness results

- `make -j2 test`: PASS. Includes parser/type/binary-codec boundaries, B+tree
  splits and overflow payloads, statement savepoints, scan-time mutations,
  engine ordering/aliases, multi-table transactions, DDL rollback, quoted table
  name isolation, cache invalidation and oversized-table fallback.
- Official public suite: **20/20 cases, 95 SQL statements**, unchanged.
- Clean staged-source export: `git checkout-index` into a separate `/tmp`
  directory, followed by `make -j2 test`, PASS. The build and tests do not rely
  on ignored binaries, old seekdb sources or the original checkout's files.
- Independent seeded reference model: 350 interleaved operation rounds with
  inserts, updates, deletes, failed multi-row inserts, explicit transactions,
  rollback/commit and filtered/unfiltered exact/ann TopK comparisons.
- Process crash tests: uncommitted rollback, acknowledged commit retention,
  vector-index visibility, crash after WAL synchronization, during data-page
  application, during recovery, and before checkpoint log retirement.
- SQL stress: 25,000 rows with 2,048-character strings, full-table update and
  rollback, external ORDER BY, forced termination and restart, using a 128 KiB
  page cache within a **48 MiB RLIMIT_AS** process address-space cap.
- Storage stress: a single transaction containing 25,000 x 4,096-byte values
  (97.7 MiB payload), full-table replacement, savepoint rollback, commit and
  restart, using a **64 KiB cache / 48 MiB RLIMIT_AS** cap.
- ASan/UBSan: public suite, functional/reference-model/crash checks and engine
  cache regression PASS. Address-space caps are omitted for sanitizer runs
  because ASan reserves a large virtual address range.

Two defects found during independent checking were fixed and retain focused
regressions: failure to create a response spool after a successful UPDATE could
misreport SQL failure; splitting variable-width B+tree keys by count could leave
a resulting page oversized. Write acknowledgements no longer depend on a
response spool, and B+tree splits now balance encoded byte sizes.

## Same-binary performance comparison

GCC 13 Release, 10,000 rows x 128 dimensions, 100 durable 100-row batches,
1,000 TopK queries, K=10, half with ordinary-column filtering. Uniform data uses
seed 20261111. Cache-on and cache-off use the same binary and workload; the
disable switch changes only the bounded search cache. Each configuration runs
three times, with independent data directories.

| Local measurement, median | Search cache off | Search cache on |
| --- | ---: | ---: |
| Write requests | 1.060741 s | 1.059238 s |
| Index construction | 0.297575 s | 0.295886 s |
| 1,000 query requests | 6.345079 s | 0.836070 s |
| Unfiltered Recall@10 | 1.0 | 1.0 |
| Filtered Recall@10 | 1.0 | 1.0 |

The measured query speedup is **7.59x**. All six rounds reopen the database and
verify all written records, categories and vector components. A separate
clustered-data run, seed 11012, using `ann` requests also produces recall 1.0 in
both groups. The current `ann` implementation performs exact search.

Raw rounds and comparison summary are in [validation/](validation/summary.json).
The benchmark times only requests; oracle generation and restart validation
are outside those intervals. `/proc` counters are process diagnostics. These
numbers do **not** implement official cgroup B/M accounting or predict ranking.
RLIMIT_AS is likewise not cgroup memory.peak, which includes page cache.

Reproduce the comparison with:

```sh
python3 tests/benchmark_compare.py --binary "$PWD/build/minivectordb" \
  --output /tmp/mvdb-comparison-new --rounds 3
```

## Limits of this validation

Docker is not installed locally. The Dockerfile pins an Ubuntu 24.04 amd64
image digest and compiler/Make versions; their public registry/package URLs
were checked, but the actual image build and read-only container execution have
not been run locally. The branch workflow includes those checks; no successful
CI result is claimed in this document.

The formal 29-case gate, hidden data, formal resource limits and ranking score
remain untested here. The Flat index is exact; there is no ANN pruning. Deleted
key slots remain tombstones, and growing payloads use append allocation without
compaction. Those tradeoffs are documented rather than inferred to satisfy
unavailable hidden workloads.
