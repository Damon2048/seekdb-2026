#!/usr/bin/env python3
"""Independent SQL oracle, transaction, process-crash and bounded-memory checks."""
import argparse
import copy
import json
import math
import os
from pathlib import Path
import random
import resource
import selectors
import signal
import struct
import subprocess
import tempfile
import time


class Client:
    def __init__(self, binary, directory, env=None, cache=131072, memory=None, ready=True):
        self.directory = Path(directory)
        self.log = open(self.directory / "test-stderr.log", "ab", buffering=0)
        self.log_offset = self.log.tell()
        def limits():
            if memory:
                resource.setrlimit(resource.RLIMIT_AS, (memory, memory))
        self.proc = subprocess.Popen(
            [str(binary), "--data-dir", str(directory), "--cache-bytes", str(cache)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.log,
            env={**os.environ, **(env or {})}, preexec_fn=limits if memory else None)
        self.buffer = b""
        self.selector = selectors.DefaultSelector()
        self.selector.register(self.proc.stdout, selectors.EVENT_READ)
        self.sequence = 0
        if ready:
            assert self.read() == {"type": "ready"}

    def read(self, timeout=15):
        deadline = time.monotonic() + timeout
        while b"\n" not in self.buffer:
            remaining = deadline - time.monotonic()
            assert remaining > 0 and self.selector.select(remaining), "response timeout"
            chunk = os.read(self.proc.stdout.fileno(), 65536)
            assert chunk, f"premature exit {self.proc.poll()}; {self.log_path()}"
            self.buffer += chunk
            assert len(self.buffer) <= 17 * 1024 * 1024
        line, self.buffer = self.buffer.split(b"\n", 1)
        return json.loads(line)

    def log_path(self):
        return (self.directory / "test-stderr.log").read_text(errors="replace")[-4000:]

    def send(self, sql=None, op="execute", mode="exact", ident=None):
        self.sequence += 1
        ident = self.sequence if ident is None else ident
        request = {"id": ident, "op": op}
        if sql is not None:
            request.update(sql=sql, search_mode=mode)
        self.proc.stdin.write((json.dumps(request, ensure_ascii=False) + "\n").encode())
        self.proc.stdin.flush()
        return ident

    def sql(self, text, error=False, mode="exact", ident=None):
        ident = self.send(text, mode=mode, ident=ident)
        result = self.read()
        assert type(result["id"]) is type(ident) and result["id"] == ident, result
        assert type(result.get("ok")) is bool and result["ok"] is not error, (text, result)
        if error:
            assert isinstance(result.get("error", {}).get("code"), str) and result["error"]["code"]
        return result

    def rows(self, text, expected, mode="exact"):
        result = self.sql(text, mode=mode)
        actual = result["rows"]
        assert len(actual) == len(expected), (text, actual[:10], expected[:10])
        for row, wanted in zip(actual, expected):
            assert len(row) == len(wanted)
            for value, target in zip(row, wanted):
                if isinstance(target, float):
                    assert type(value) in (int, float) and math.isfinite(value) and math.isclose(value, target, rel_tol=1e-5, abs_tol=1e-5), (value, target)
                else:
                    assert value == target, (text, value, target)
        return result

    def close(self):
        if self.proc.poll() is None:
            ident = self.send(op="shutdown")
            assert self.read() == {"id": ident, "ok": True}
            assert self.proc.wait(timeout=15) == 0
            assert not self.buffer and self.proc.stdout.read() == b""
        self.selector.close()
        self.log.close()

    def kill(self):
        self.proc.kill()
        self.proc.wait(timeout=10)
        self.selector.close()
        self.log.close()

    def fault(self, name):
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            text = (self.directory / "test-stderr.log").read_bytes()[self.log_offset:]
            if ("FAULT " + name).encode() in text:
                return
            assert self.proc.poll() is None, self.log_path()
            time.sleep(0.01)
        raise AssertionError(("fault hook not reached", name, self.log_path()))


def functional(binary, root):
    db = Client(binary, root)
    db.sql("CREATE TABLE t (id BIGINT PRIMARY KEY, tag VARCHAR(3), n BIGINT, v VECTOR(2));", ident=9007199254740993)
    db.sql("INSERT INTO t VALUES (-9223372036854775808,'你好🙂',9223372036854775807,'[16777217,0]'),(2,'a',2,'[16777216,0]');", ident="large id")
    db.rows("SELECT id FROM t ORDER BY n DESC;", [[-9223372036854775808], [2]])
    db.rows("SELECT id,L2_DISTANCE(v,'[16777216,0]') AS d FROM t ORDER BY d LIMIT 2;", [[-9223372036854775808, 0.0], [2, 0.0]])
    for sql in (
        "INSERT INTO t VALUES (3,'long',0,'[0,0]');",
        "INSERT INTO t VALUES (9223372036854775808,'x',0,'[0,0]');",
        "INSERT INTO t VALUES (3,'x',-9223372036854775809,'[0,0]');",
        "INSERT INTO t VALUES (3,'x',0,'[NaN,0]');",
        "INSERT INTO t VALUES (3,'x',0,'[Infinity,0]');",
        "INSERT INTO t VALUES (3,'x',0,'[3.5e38,0]');",
        "INSERT INTO t VALUES (3,'x',0,'[0]');",
        "UPDATE t SET id=9 WHERE id=2;",
        "SELECT missing FROM t;", "SELECT id FROM t WHERE missing=1;",
        "SELECT COUNT(*) FROM t;", "SELECT id FROM t WHERE id=1 OR id=2;",
        "ALTER TABLE t ADD x BIGINT;", "CREATE TABLE bad(id BIGINT);",
        "CREATE TABLE bad(id BIGINT PRIMARY KEY,v VECTOR(0));",
        "CREATE TABLE bad(id BIGINT PRIMARY KEY,v VECTOR(1),w VECTOR(2));",
    ):
        db.sql(sql, error=True)
    db.sql("BEGIN;")
    db.sql("UPDATE t SET tag='改' WHERE id=2;")
    db.sql("INSERT INTO t VALUES (4,'x',0,'[0,0]'),(2,'x',0,'[0,0]');", error=True)
    db.rows("SELECT id,tag FROM t WHERE id>0 ORDER BY id;", [[2, "改"]])
    db.sql("CREATE VECTOR INDEX vi ON t(v);")
    db.sql("COMMIT;")
    db.close()
    db = Client(binary, root)
    db.rows("SELECT tag FROM t WHERE id=2;", [["改"]])
    db.sql("BEGIN;")
    os.chmod(root, 0o500)
    try:
        # Write acknowledgements need no temporary response file. Previously a
        # spool allocation error reported failure after this UPDATE took effect.
        db.sql("UPDATE t SET n=99 WHERE id=2;")
    finally:
        os.chmod(root, 0o700)
    db.rows("SELECT n FROM t WHERE id=2;", [[99]])
    db.sql("ROLLBACK;")
    db.sql("BEGIN;")
    db.sql("UPDATE t SET v='[0,0]' WHERE id=2;")
    db.rows("SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM t WHERE id>0 ORDER BY d LIMIT 10;", [[2, 0.0]], mode="ann")
    db.sql("DELETE FROM t;")
    db.sql("ROLLBACK;")
    db.rows("SELECT id FROM t ORDER BY id;", [[-9223372036854775808], [2]])
    db.sql("CREATE TABLE extremes(id BIGINT PRIMARY KEY,v VECTOR(2));")
    db.sql("INSERT INTO extremes VALUES(1,'[3e38,-3e38]');")
    value = db.sql("SELECT L2_DISTANCE(v,'[-3e38,3e38]') AS d FROM extremes;")["rows"][0][0]
    f = struct.unpack("f", struct.pack("f", 3e38))[0]
    assert math.isclose(value, math.sqrt(8 * float(f) ** 2), rel_tol=1e-6)
    db.sql("CREATE TABLE strings(id BIGINT PRIMARY KEY,s VARCHAR(4));")
    db.sql("INSERT INTO strings VALUES(1,'a;''b'),(2,'\n🙂');")
    db.rows("SELECT s FROM strings ORDER BY id;", [["a;'b"], ["\n🙂"]])
    db.sql("CREATE TABLE empty(id BIGINT PRIMARY KEY,n BIGINT);")
    db.sql("SELECT id FROM empty WHERE nonexistent=1;", error=True)
    db.sql("SELECT id FROM empty ORDER BY nonexistent;", error=True)
    db.sql("SELECT nonexistent FROM empty LIMIT 0;", error=True)
    db.sql("SELECT L2_DISTANCE(v,'[0]') AS d FROM t LIMIT 0;", error=True)
    db.sql("INSERT INTO empty VALUES(1,1); INSERT INTO empty VALUES(2,2);", error=True)
    db.rows("SELECT id FROM empty;", [])
    for malformed in (
        '{"id":77,"id":78,"op":"execute","sql":"DELETE FROM t;"}',
        '{"id":77,"op":"execute","sql":"DELETE FROM t;","search_mode":"bad"}',
        '{"id":77,"op":"execute","sql":"\\ud800"}',
    ):
        db.proc.stdin.write((malformed + "\n").encode())
        db.proc.stdin.flush()
        assert db.read()["ok"] is False
    db.sql("BEGIN;")
    db.sql("DELETE FROM t;")
    db.close()
    db = Client(binary, root)
    db.rows("SELECT id FROM t ORDER BY id;", [[-9223372036854775808], [2]])
    db.sql("BEGIN;")
    db.sql("INSERT INTO t VALUES(42,'x',1,'[0,0]');")
    db.proc.send_signal(signal.SIGTERM)
    assert db.proc.wait(timeout=15) == 0
    db.close()
    db = Client(binary, root)
    db.rows("SELECT id FROM t ORDER BY id;", [[-9223372036854775808], [2]])
    db.close()


def randomized(binary, root):
    randomizer = random.Random(20261111)
    db = Client(binary, root)
    db.sql("CREATE TABLE r(id BIGINT PRIMARY KEY,tag VARCHAR(8),n BIGINT,v VECTOR(3));")
    db.sql("CREATE VECTOR INDEX ri ON r(v);")
    rows, snapshot = {}, None
    for iteration in range(350):
        op = randomizer.randrange(9)
        key = randomizer.randrange(-20, 40)
        if op == 0 and snapshot is None:
            db.sql("BEGIN;"); snapshot = copy.deepcopy(rows)
        elif op == 1 and snapshot is not None:
            if randomizer.randrange(2):
                db.sql("ROLLBACK;"); rows = snapshot
            else:
                db.sql("COMMIT;")
            snapshot = None
        elif op in (2, 3):
            tag, n = randomizer.choice(["a", "b", "中文"]), randomizer.randrange(-4, 5)
            vector = [randomizer.randrange(-8, 9) / 4 for _ in range(3)]
            sql = f"INSERT INTO r VALUES({key},'{tag}',{n},'{json.dumps(vector)}');"
            db.sql(sql, error=key in rows)
            if key not in rows:
                rows[key] = [tag, n, vector]
        elif op == 4:
            n = randomizer.randrange(-4, 5)
            result = db.sql(f"UPDATE r SET n={n},v='[1,0,0]' WHERE id={key};")
            assert result["affected_rows"] == int(key in rows)
            if key in rows:
                rows[key][1:] = [n, [1.0, 0.0, 0.0]]
        elif op == 5:
            result = db.sql(f"DELETE FROM r WHERE id={key};")
            assert result["affected_rows"] == int(key in rows)
            rows.pop(key, None)
        elif op == 6 and rows:
            existing = next(iter(rows))
            db.sql(f"INSERT INTO r VALUES(100000,'x',0,'[0,0,0]'),({existing},'x',0,'[0,0,0]');", error=True)
        else:
            db.rows("SELECT id,tag,n FROM r ORDER BY n DESC;", [[k, *v[:2]] for k, v in sorted(rows.items(), key=lambda item: (-item[1][1], item[0]))])
        tag = randomizer.choice([None, "a", "b", "中文", "absent"])
        query = [randomizer.randrange(-8, 9) / 4 for _ in range(3)]
        k = randomizer.randrange(0, 12)
        matches = [(key, math.sqrt(sum((a - b) ** 2 for a, b in zip(value[2], query)))) for key, value in rows.items() if tag is None or value[0] == tag]
        expected = [[key, distance] for key, distance in sorted(matches, key=lambda item: (item[1], item[0]))[:k]]
        where = "" if tag is None else f" WHERE tag='{tag}'"
        db.rows(f"SELECT id,L2_DISTANCE(v,'{json.dumps(query)}') AS d FROM r{where} ORDER BY d LIMIT {k};", expected, mode="ann" if iteration % 2 else "exact")
    if snapshot is not None:
        db.sql("COMMIT;")
    db.close()
    db = Client(binary, root)
    db.rows("SELECT id,tag,n FROM r ORDER BY id;", [[key, *value[:2]] for key, value in sorted(rows.items())])
    db.close()


def crashes(binary, root):
    db = Client(binary, root)
    db.sql("CREATE TABLE c(id BIGINT PRIMARY KEY,n BIGINT);")
    db.sql("INSERT INTO c VALUES(1,10);")
    db.sql("CREATE TABLE cv(id BIGINT PRIMARY KEY,v VECTOR(2));")
    db.sql("INSERT INTO cv VALUES(1,'[3,4]');")
    db.sql("CREATE VECTOR INDEX cvi ON cv(v);")
    db.sql("BEGIN;")
    db.sql("INSERT INTO c VALUES(2,20);")
    db.sql("UPDATE cv SET v='[0,0]' WHERE id=1;")
    db.sql("INSERT INTO cv VALUES(2,'[0,0]');")
    db.kill()
    db = Client(binary, root)
    db.rows("SELECT id,n FROM c ORDER BY id;", [[1, 10]])
    db.rows("SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM cv ORDER BY d LIMIT 10;", [[1, 5.0]], mode="ann")
    db.sql("INSERT INTO c VALUES(3,30);")
    db.sql("BEGIN;")
    db.sql("UPDATE cv SET v='[2,0]' WHERE id=1;")
    db.sql("INSERT INTO cv VALUES(2,'[1,0]');")
    db.sql("COMMIT;")
    db.kill()
    db = Client(binary, root)
    db.rows("SELECT id,n FROM c ORDER BY id;", [[1, 10], [3, 30]])
    db.rows("SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM cv ORDER BY d LIMIT 10;", [[2, 1.0], [1, 2.0]], mode="ann")
    db.close()
    for point, first in [("after_wal_sync", 1000), ("during_apply", 2000)]:
        db = Client(binary, root, env={"MVDB_FAULT_POINT": point})
        db.send("INSERT INTO c VALUES" + ",".join(f"({first+i},{i})" for i in range(200)) + ";")
        db.fault(point)
        db.kill()
        if point == "during_apply":
            recovering = Client(binary, root, env={"MVDB_FAULT_POINT": "during_recovery"}, ready=False)
            recovering.fault("during_recovery")
            recovering.kill()
        db = Client(binary, root)
        db.rows(f"SELECT id,n FROM c WHERE id>={first} AND id<{first+200} ORDER BY id;", [[first+i, i] for i in range(200)])
        db.close()
    db = Client(binary, root, env={"MVDB_FAULT_POINT": "before_checkpoint_reset"})
    db.sql("INSERT INTO c VALUES(9999,99);")
    db.send(op="shutdown")
    db.fault("before_checkpoint_reset")
    db.kill()
    db = Client(binary, root)
    db.rows("SELECT n FROM c WHERE id=9999;", [[99]])
    db.close()


def out_of_core(binary, root, stress):
    count = 25000 if stress else 1500
    text = "x" * 2048
    db = Client(binary, root, memory=48 * 1024 * 1024)
    db.sql("CREATE TABLE large(id BIGINT PRIMARY KEY,s VARCHAR(2048),v VECTOR(4));")
    for start in range(0, count, 100):
        db.sql("INSERT INTO large VALUES" + ",".join(f"({i},'{text}','[1,2,3,4]')" for i in range(start, min(start+100, count))) + ";")
    db.sql("BEGIN;")
    db.sql("UPDATE large SET s='changed';")
    db.sql("ROLLBACK;")
    db.rows("SELECT id FROM large WHERE s='changed';", [])
    db.rows("SELECT id FROM large ORDER BY id DESC LIMIT 3;", [[count-1], [count-2], [count-3]])
    # No LIMIT exercises external ordering, without a large response payload.
    result = db.sql("SELECT id FROM large ORDER BY id DESC;")
    assert result["rows"] == [[i] for i in range(count-1, -1, -1)]
    db.kill()
    db = Client(binary, root, memory=48 * 1024 * 1024)
    db.rows(f"SELECT s FROM large WHERE id={count-1};", [[text]])
    db.close()
    return count


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--stress", action="store_true")
    parser.add_argument("--skip-crash-hooks", action="store_true")
    parser.add_argument("--skip-memory", action="store_true", help="for ASan, whose virtual reservation conflicts with RLIMIT_AS")
    args = parser.parse_args()
    binary = args.binary.resolve()
    repo = Path(__file__).resolve().parent.parent
    with tempfile.TemporaryDirectory(prefix="mvdb-regression-") as temporary:
        root = Path(temporary)
        report = root / "public"
        command = json.dumps([str(binary), "--data-dir", "{data_dir}"])
        subprocess.run(["python3", str(repo / "protocol_check/run.py"), "--command", command, "--output", str(report)], check=True)
        for name, function in [("functional", functional), ("randomized", randomized), ("crashes", crashes)]:
            if name == "crashes" and args.skip_crash_hooks:
                continue
            directory = root / name
            directory.mkdir()
            start = time.monotonic()
            function(binary, directory)
            print(f"PASS {name} ({time.monotonic()-start:.2f}s)", flush=True)
        if not args.skip_memory:
            directory = root / "out-of-core"
            directory.mkdir()
            count = out_of_core(binary, directory, args.stress)
            print(f"PASS out-of-core: {count} rows, 128 KiB cache, 48 MiB address-space limit", flush=True)


if __name__ == "__main__":
    main()
