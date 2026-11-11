# MiniVectorDB

MiniVectorDB is an original C++20 implementation for the OceanBase 2026
`2026-competition-round2` task. It is a single-process, single-client database,
with a disk-backed storage engine, SQL subset, exact vector search, transactions
and process-crash recovery. It does not embed a database or vector-index library.

## Build and run

On Ubuntu 24.04 with GCC 13 and GNU Make:

```sh
make -j2
./build/minivectordb --data-dir /tmp/mvdb-example
```

The default directory is `/data`; `VECTORDB_DATA_DIR` and `--data-dir PATH` can
override it. `--cache-bytes BYTES` sets the bounded storage page cache (default
4 MiB, minimum 64 KiB). Common small-table TopK queries can additionally use a
single columnar search cache bounded to 8 MiB. `MVDB_DISABLE_SEARCH_CACHE=1`
disables that cache. Oversized tables and unsupported query shapes retain disk
scanning. These are cache budgets, not claims about total container memory;
parsing, result assembly, allocator overhead and kernel page cache also count
toward the platform's memory limit.

The Dockerfile builds from source in an Ubuntu 24.04 amd64 image pinned by
digest, pins the compiler and Make package versions, and statically links the
C++ compiler runtimes. Ubuntu supplies the libc development dependencies through
its package repository. There are no third-party application dependencies to
download at runtime.

```sh
docker build -t minivectordb:q0 .
docker run --rm -i --network none --read-only \
  --mount type=volume,src=mvdb-data,dst=/data minivectordb:q0
```

Do not allocate a TTY or start a network server. The database writes only to its
data directory. Diagnostic output goes to stderr.

## Protocol

Follow [STDIO_PROTOCOL.md](STDIO_PROTOCOL.md). The current released driver uses
JSON Lines, including SQL inside each request, despite the older Q0 prose about
not using a JSON wrapper. Startup performs recovery before emitting exactly
`{"type":"ready"}`. Every request produces one response and a newline.

Example input after the ready handshake:

```jsonl
{"id":1,"op":"execute","sql":"CREATE TABLE docs(id BIGINT PRIMARY KEY,category VARCHAR(16),v VECTOR(2));"}
{"id":2,"op":"execute","sql":"INSERT INTO docs VALUES(1,'db','[3,4]'),(2,'other','[0,0]');"}
{"id":3,"op":"execute","sql":"SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM docs WHERE category='db' ORDER BY d LIMIT 10;","search_mode":"exact"}
{"id":4,"op":"execute","sql":"BEGIN;"}
{"id":5,"op":"execute","sql":"DELETE FROM docs WHERE id=1;"}
{"id":6,"op":"execute","sql":"ROLLBACK;"}
{"id":7,"op":"shutdown"}
```

Reopening the same directory preserves the two committed records. A normal
shutdown, EOF or graceful termination rolls back an outstanding transaction.
A forced process termination does not require a shutdown request for durability.
Request IDs and BIGINT values retain their integer precision. Responses are
assembled in an unlinked temporary file before publication, with a 16 MiB limit.

## SQL and vector semantics

- `CREATE TABLE`, one BIGINT primary key, `BIGINT`, `VARCHAR(n)`, `VECTOR(n)`.
- `INSERT`, including column lists and multiple rows; `UPDATE` and `DELETE` with
  predicates; no primary-key updates.
- `SELECT *` or projections, `L2_DISTANCE`, aliases, `= < <= > >=`, `AND`,
  `ORDER BY`, `ASC`/`DESC`, and `LIMIT`.
- `BEGIN`, `COMMIT`, `ROLLBACK`, statement savepoints and autocommit writes.
- `CREATE VECTOR INDEX name ON table(vector_column)`, transactionally maintained
  exact Flat index; `exact` and `ann` requests currently both produce exact
  results. Approximate pruning is deliberately not part of this first version.

Vectors are converted to finite float32 before storage and query evaluation;
NaN, infinity, float32 overflow and mismatched dimensions are errors. Distance
accumulation uses double and returns Euclidean distance. Filters are applied
before TopK, and equal ordering keys are resolved by ascending primary key.
VARCHAR lengths count valid Unicode code points, not UTF-8 bytes. Unsupported
syntax is rejected, including NULL, JOIN, aggregates, subqueries and ALTER TABLE.

A failed statement is rolled back independently. Earlier successful statements
in the same explicit transaction remain available for commit or rollback.
Catalog, table records and vector-index changes share the same storage
transaction. The implementation plan and recovery invariants are documented in
[docs/minivectordb-plan.md](docs/minivectordb-plan.md).

## Verification

```sh
make test
python3 tests/regression.py --binary "$PWD/build/minivectordb" --stress
python3 tests/benchmark.py --binary "$PWD/build/minivectordb"
python3 tests/benchmark.py --binary "$PWD/build/minivectordb" --disable-search-cache
make debug
```

The regression runner executes the unchanged official 20-case/95-SQL public
suite, additional type and transaction counterexamples, a seeded independent
Python reference model, controlled crash/recovery interruptions, external
sorting, and a low-cache workload. `--stress` grows the payload beyond the
database process's 48 MiB address-space limit. This checks process allocations;
it is not a substitute for formal cgroup memory.peak accounting.

The benchmark uses `math.dist` as an independent oracle, verifies both filtered
and unfiltered recall, and reopens the database to check acknowledged data.
Its latency and `/proc` process counters are local diagnostics, not the official
cgroup T/B/M score. No hidden tests, platform credentials, or precomputed
benchmark answers are included.

The B+ tree retains deleted key slots as tombstones. Values that fit their prior
extent are updated in place through the transactional pager; growing values use
packed append allocation. This version has no background compaction or payload
space reclamation, so sustained grow/delete churn can increase disk usage.

GitHub Actions runs native tests, sanitizer checks and the actual Docker image's
read-only public protocol tests on this branch. Local Docker verification still
requires an installed, running Docker daemon.

Storage supports deterministic test stops through `MVDB_FAULT_POINT` with
`after_wal_sync`, `during_apply`, `during_recovery`, or `before_checkpoint_reset`.
These are disabled normally. The regression parent kills the stopped process
and restarts it without the fault variable.

Selected actual prompts, implementation records and measured verification
results are stored in `agent/conversation.json`. Agent-authored work is identified
as such; it is not presented as student-authored understanding or fabricated
learning evidence. The [validation report](docs/minivectordb-validation.md)
records actual local measurements, raw rounds, correctness checks and
environment limitations.
