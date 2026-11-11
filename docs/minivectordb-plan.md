# Q0 implementation plan and correctness contracts

The implementation order is protocol and SQL, bounded disk storage, transaction
atomicity, crash recovery, vector-index maintenance, then measured performance.
This document records the plan; test outputs distinguish completed work from
future work. No third-party participant implementation is copied into this code.

## 1. Protocol, parser and typed values

Implement the released JSONL ready/execute/shutdown contract. Keep number tokens
lossless until their destination type is known; a BIGINT must never pass through
double. Validate UTF-8, SQL token boundaries, trailing input, vector dimensions
and finite float32 conversion before publishing changes. Bind all referenced
columns even for empty inputs and LIMIT 0.

Acceptance: official handshake and basic SQL cases, int64 extrema/overflow,
Unicode lengths, escaped strings and semicolons, malformed vectors and
unsupported statements. SQL errors leave the connection usable.

## 2. Storage and bounded scans

Use a self-implemented persistent ordered KV layer with binary schema and row
encodings, an on-disk B+ tree, overflow payload pages and an explicitly bounded
page cache. Prefix scans stream records. Record identity uses table-name length
isolation and a sign-adjusted big-endian primary key, so adjacent keyspaces
cannot overlap and int64 ordering remains exact.

Catalog metadata lives inside the same transactional store as records. No
full-table snapshot is loaded on startup. Query ordering uses a bounded TopK
heap or external runs and merging, rather than materializing arbitrary tables.
Temporary files and spill files remain under the selected data directory.

Acceptance: restart multiple tables; records wider than a page; data and a
transaction working set larger than the configured cache; bounded scans and
sorting under an address-space cap.

## 3. Transactions and statement atomicity

Single-client execution removes the need for MVCC and concurrent lock managers.
It does not remove statement savepoints, read-your-writes or durable commit.
Each write outside BEGIN starts an implicit transaction. Each write inside a
transaction creates a savepoint. Failure rolls back only to that savepoint.

Uncommitted page images are staged separately from committed database pages;
transaction staging and undo can spill to disk. Table changes, schema changes
and exact vector-index entries commit or roll back together.

Acceptance: duplicate keys late in a multi-row INSERT; failed UPDATE after
earlier matches; failures after an earlier successful transaction statement;
commit/rollback across tables and vector changes; close with an open transaction.

## 4. Commit, checkpoint and repeated crash recovery

Commit appends bounded full-page redo records and an integrity-checked commit
boundary to WAL, synchronizes WAL, then applies committed page images. A success
response follows the durable commit boundary. Data pages need not all be
synchronized for each transaction while authoritative redo remains available.

Checkpoint synchronizes database files before retiring their redo. Recovery
replays complete committed transactions only; replaying an absolute page image
is idempotent. Uncommitted staging is discarded. Recovery must leave its redo
available until all replayed pages are safely reflected in the data file, so
interrupting recovery again cannot lose an acknowledged transaction.

Acceptance: kill before commit, after acknowledged commit, after WAL sync,
during page application, during recovery, and before checkpoint log retirement.
Verify records and vector queries after every restart. Never infer durability
from normal-close tests alone.

## 5. Vector correctness before approximation

Begin with an exact Flat index stored in the same transactional KV engine.
Insertion, replacement and deletion maintain it with the corresponding record.
Compute squared distances in double over stored float32 values; take square
roots for SQL-visible distances and use primary keys to resolve ties. Both
request modes initially return exact results, with recall 1.0.

Acceptance: compare independent brute-force truth for filtered and unfiltered
queries, float32 rounding, extreme finite vectors, equal distances, empty sets,
K larger than the eligible set, index updates, rollback and restart.

## 6. Performance after passing correctness

Measure the default 10,000 x 128 workload with 100-row durable write batches
and 1,000 TopK queries. Keep the benchmark oracle outside measured requests.
Report local request latency and process counters honestly, separately from
official cgroup B/M and ranking scores.

Initial optimizations are bounded TopK selection, key-ordered scanning, reduced
decoding for unfiltered vector queries and bounded caching. A single small-table
columnar cache is capped at 8 MiB and invalidated by every non-SELECT statement;
larger tables retain disk scans. Its environment disable switch allows same-
binary correctness and performance comparisons. Investigate IVF or
graph pruning only if it improves measured cost while both recall groups remain
at least 0.95 across independent seeds. Uniform data and selective filtering
must be evaluated, not only clustered embeddings.

No performance shortcut may weaken commit synchronization, filtering, precision,
statement atomicity or current-record visibility. Near-tie distance results
must retain double-precision correctness even if SIMD screening is introduced.

## Delivery

Build from source with the Dockerfile, record exact local checks and limitations,
retain authentic role-labelled learning material within 128 KiB, and commit all
materials together as `Q0：MiniVectorDB`. Push the completed branch to the user's
origin repository and verify that its remote SHA equals the tested commit.
