#!/usr/bin/env python3
"""Focused execution contracts beyond the public and randomized test suites."""
import argparse
from pathlib import Path
import tempfile
from regression import Client


def cache_lifecycle(binary, directory):
    db = Client(binary, directory, env={"MVDB_CACHE_TRACE": "1", "MVDB_DISABLE_SEARCH_CACHE": "0"})
    db.sql("CREATE TABLE cache_rows(id BIGINT PRIMARY KEY,v VECTOR(2),tag VARCHAR(16),n BIGINT);")
    db.sql("INSERT INTO cache_rows VALUES(1,'[0,0]','a',1),(2,'[2,0]','b',2),(3,'[1,0]','a',3);")
    query = "SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM cache_rows ORDER BY d LIMIT 10;"
    baseline = [[1, 0.0], [3, 1.0], [2, 2.0]]
    db.rows(query, baseline)
    db.rows("SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM cache_rows WHERE n>=2 AND tag='a' ORDER BY d LIMIT 10;", [[3, 1.0]])
    db.sql("BEGIN;")
    db.sql("UPDATE cache_rows SET v='[5,0]' WHERE id=1;")
    db.sql("DELETE FROM cache_rows WHERE id=3;")
    db.sql("INSERT INTO cache_rows VALUES(4,'[0,0]','a',4);")
    db.rows(query, [[4, 0.0], [2, 2.0], [1, 5.0]], mode="ann")
    db.sql("ROLLBACK;")
    db.rows(query, baseline)
    db.sql("INSERT INTO cache_rows VALUES(99,'[0,0]','a',99),(1,'[0,0]','a',1);", error=True)
    db.rows(query, baseline)
    db.sql("CREATE VECTOR INDEX cache_index ON cache_rows(v);")
    db.rows(query, baseline, mode="ann")
    before = Path(directory, "test-stderr.log").read_text().count("CACHE built")
    db.sql("SELECT missing FROM cache_rows;", error=True)
    db.rows(query, baseline)
    after = Path(directory, "test-stderr.log").read_text().count("CACHE built")
    assert after == before + 1, "query exceptions must invalidate the search cache"
    db.sql("BEGIN;")
    db.sql("UPDATE cache_rows SET v='[3,0]' WHERE id=1;")
    db.rows(query, [[3, 1.0], [2, 2.0], [1, 3.0]])
    db.sql("COMMIT;")
    db.rows(query, [[3, 1.0], [2, 2.0], [1, 3.0]])
    db.close()
    db = Client(binary, directory)
    db.rows(query, [[3, 1.0], [2, 2.0], [1, 3.0]])
    db.close()


def cache_fallbacks(binary, directory):
    db = Client(binary, directory, env={"MVDB_CACHE_TRACE": "1", "MVDB_DISABLE_SEARCH_CACHE": "0"})
    db.sql("CREATE TABLE cardinality(id BIGINT PRIMARY KEY,v VECTOR(2),tag VARCHAR(16));")
    for start in range(0, 300, 100):
        db.sql("INSERT INTO cardinality VALUES" + ",".join(f"({i},'[{i},0]','tag_{i:03d}')" for i in range(start, start + 100)) + ";")
    db.rows("SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM cardinality ORDER BY d LIMIT 1;", [[0, 0.0]])
    for _ in range(2):
        db.rows("SELECT id,L2_DISTANCE(v,'[299,0]') AS d FROM cardinality WHERE tag='tag_299' ORDER BY d LIMIT 2;", [[299, 0.0]], mode="ann")
    # 2200 * 1024 * 4 = 8.59 MiB of vectors alone, so this table must
    # remain on the bounded disk path. Repeated queries must not retry builds.
    dimensions, count = 1024, 2200
    stored = "[1," + ",".join("0" for _ in range(dimensions - 1)) + "]"
    zero = "[" + ",".join("0" for _ in range(dimensions)) + "]"
    db.sql(f"CREATE TABLE oversized(id BIGINT PRIMARY KEY,v VECTOR({dimensions}));")
    for start in range(0, count, 100):
        db.sql("INSERT INTO oversized VALUES" + ",".join(f"({i},'{stored}')" for i in range(start, start + 100)) + ";")
    db.sql("CREATE VECTOR INDEX oversized_index ON oversized(v);")
    rejected_before = Path(directory, "test-stderr.log").read_text().count("CACHE rejected")
    for mode in ["exact", "ann", "exact"]:
        db.rows(f"SELECT id,L2_DISTANCE(v,'{zero}') AS d FROM oversized ORDER BY d LIMIT 2;", [[0, 1.0], [1, 1.0]], mode=mode)
    rejected_after = Path(directory, "test-stderr.log").read_text().count("CACHE rejected")
    assert rejected_after == rejected_before + 1, "oversized tables must not be rebuilt for every query"
    db.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, type=Path)
    args = parser.parse_args()
    binary = args.binary.resolve()
    with tempfile.TemporaryDirectory(prefix="mvdb-engine-") as directory:
        db = Client(binary, directory)
        # Neither the primary key nor the vector is at the usual row position.
        db.sql("CREATE TABLE unusual(v VECTOR(2),score BIGINT,id BIGINT PRIMARY KEY,tag VARCHAR(8));")
        db.sql("INSERT INTO unusual VALUES('[1,0]',7,8,'b'),('[-1,0]',7,3,'a'),('[0,0]',7,1,'a'),('[0,2]',2,5,'z');")
        db.rows("SELECT id FROM unusual ORDER BY score DESC;", [[1], [3], [8], [5]])
        db.rows("SELECT id FROM unusual ORDER BY score ASC;", [[5], [1], [3], [8]])
        db.rows("SELECT id FROM unusual ORDER BY score DESC,tag DESC;", [[8], [1], [3], [5]])
        db.rows("SELECT tag FROM unusual ORDER BY score DESC,id DESC;", [["b"], ["a"], ["a"], ["z"]])
        db.rows("SELECT id,score AS priority FROM unusual ORDER BY priority DESC,id ASC;", [[1, 7], [3, 7], [8, 7], [5, 2]])
        db.rows("SELECT tag FROM unusual ORDER BY L2_DISTANCE(v,'[0,0]'),id ASC;", [["a"], ["a"], ["b"], ["z"]])
        for mode in ["exact", "ann"]:
            db.rows("SELECT id,L2_DISTANCE(v,'[0,0]') AS distance FROM unusual ORDER BY distance DESC;", [[5, 2.0], [3, 1.0], [8, 1.0], [1, 0.0]], mode=mode)
        db.sql("CREATE VECTOR INDEX unusual_index ON unusual(v);")
        db.rows("SELECT id,L2_DISTANCE(v,'[0,0]') AS distance FROM unusual ORDER BY distance;", [[1, 0.0], [3, 1.0], [8, 1.0], [5, 2.0]], mode="ann")
        db.rows("SELECT * FROM unusual WHERE id=3;", [[[-1, 0], 7, 3, "a"]])
        # Empty/zero-limit plans must still bind and validate their expressions.
        db.sql("SELECT missing FROM unusual LIMIT 0;", error=True)
        db.sql("SELECT id FROM unusual ORDER BY missing LIMIT 0;", error=True)
        db.rows("SELECT id FROM unusual WHERE tag='longer than the storage width';", [])
        db.rows("SELECT id FROM unusual ORDER BY id LIMIT 0;", [])

        db.sql("BEGIN;")
        db.sql("CREATE TABLE provisional(id BIGINT PRIMARY KEY,v VECTOR(2));")
        db.sql("INSERT INTO provisional VALUES(9,'[1,2]');")
        db.sql("CREATE VECTOR INDEX provisional_index ON provisional(v);")
        db.rows("SELECT id FROM provisional;", [[9]])
        db.sql("ROLLBACK;")
        db.sql("SELECT id FROM provisional;", error=True)
        # Rolled-back metadata does not reserve either table or index names.
        db.sql("CREATE TABLE provisional(id BIGINT PRIMARY KEY,v VECTOR(2));")
        db.sql("INSERT INTO provisional VALUES(9,'[1,2]');")
        db.sql("BEGIN;")
        db.sql("CREATE VECTOR INDEX provisional_index ON provisional(v);")
        db.sql("UPDATE provisional SET v='[9,9]' WHERE id=9;")
        db.sql("DELETE FROM unusual WHERE id=1;")
        db.sql("ROLLBACK;")
        db.rows("SELECT id,L2_DISTANCE(v,'[1,2]') AS d FROM provisional ORDER BY d;", [[9, 0.0]], mode="ann")
        db.rows("SELECT id FROM unusual ORDER BY id;", [[1], [3], [5], [8]])
        db.sql("CREATE VECTOR INDEX provisional_index ON provisional(v);")
        db.sql("BEGIN;")
        db.sql("UPDATE provisional SET v='[0,0]' WHERE id=9;")
        db.sql("UPDATE unusual SET tag='committed' WHERE id=1;", error=True)  # width 8
        db.sql("UPDATE unusual SET tag='done' WHERE id=1;")
        db.sql("COMMIT;")
        db.close()
        db = Client(binary, directory)
        db.rows("SELECT tag FROM unusual WHERE id=1;", [["done"]])
        db.rows("SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM provisional ORDER BY d;", [[9, 0.0]], mode="ann")

        for name, key in [("a", 11), ("a/b", 22), ("a/", 33), ("a/b/c", 44)]:
            db.sql(f'CREATE TABLE "{name}"(id BIGINT PRIMARY KEY,value BIGINT);')
            db.sql(f'INSERT INTO "{name}" VALUES({key},{key+1});')
        db.sql("BEGIN;")
        db.sql('UPDATE "a/b" SET value=99;')
        db.sql('DELETE FROM "a/";')
        db.sql("ROLLBACK;")
        db.close()
        db = Client(binary, directory)
        for name, key in [("a", 11), ("a/b", 22), ("a/", 33), ("a/b/c", 44)]:
            db.rows(f'SELECT id,value FROM "{name}";', [[key, key+1]])
        db.close()
    with tempfile.TemporaryDirectory(prefix="mvdb-cache-lifecycle-") as directory:
        cache_lifecycle(binary, directory)
    with tempfile.TemporaryDirectory(prefix="mvdb-cache-fallback-") as directory:
        cache_fallbacks(binary, directory)
    print("PASS engine ordering, aliases, unusual column positions, DDL rollback, multi-table transactions, quoted-name isolation")
    print("PASS cache invalidation, high-cardinality fallback and oversized-table negative caching")


if __name__ == "__main__":
    main()
