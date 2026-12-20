"""Verify the official Windows sqlite3.exe with independent transactions and WAL readers."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("exe", type=Path)
parser.add_argument("--engine", choices=("jit", "interp"), default="jit")
args = parser.parse_args()
runner = args.runner.resolve(strict=True)
if not args.exe.is_file():
    print("Windows sqlite3.exe missing. Run scripts/win64/fetch-sqlite.sh first.")
    raise SystemExit(77)
digest = "12fcfacba589ec810d824688074c7b5065e0f117378fc5a50a3816a9dc158b18"
if hashlib.sha256(args.exe.read_bytes()).hexdigest() != digest:
    raise SystemExit("Incorrect SQLite x64 shell digest")

cities = ("София", "京都", "Δοκιμή")
rows = [(i, cities[i % 3], (37*i+11) % 997) for i in range(1024)]
aggregate = "wal\n"
for city in sorted(cities):
    values = [r[2] for r in rows if r[1] == city]
    aggregate += f"{city}|{len(values)}|{sum(values)}\n"
aggregate += "ok\n"

with tempfile.TemporaryDirectory(prefix="sqlite-", dir=runner.parent) as temp:
    host = Path(temp)
    prefix = host / "drive"
    home = host / "home"
    home.mkdir()
    prefix.mkdir()
    env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), TMPDIR=str(home))
    database = prefix / "資料 Ω.sqlite"
    cmd = [runner, "--engine", args.engine, "--limit", "1500000000", "--stats", "--prefix", prefix,
           args.exe.resolve(), "-batch", "-bail", "C:\\" + database.name]
    totals = {"jit_instructions": 0, "interpreted": 0, "services": 0, "fallback": 0}
    start = time.perf_counter()

    def inspect(label, rc, stdout, stderr, error=""):
        expected = 1 if error else 0
        lines = stderr.splitlines()
        if rc != expected or not lines:
            raise SystemExit(f"{label} exited {rc} {stdout[:400]!r} {stderr[-500:]!r}")
        stats = json.loads(lines[-1])
        diagnostic = b"\n".join(lines[:-1])
        if error:
            assert error.encode() in diagnostic and not stdout, (stdout, diagnostic)
        else:
            assert not diagnostic, diagnostic
        assert stats["exit_code"] == expected and stats["host"] == "arm64", stats
        assert not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (args.engine == "jit"), stats
        assert bool(stats["interpreted"]) == (args.engine == "interp"), stats
        for key in totals:
            totals[key] += stats[key]
        return stdout.decode().replace("\r\n", "\n")

    def query(label, sql, expected="", error=""):
        result = subprocess.run([*cmd, sql], env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
        text = inspect(label, result.returncode, result.stdout, result.stderr, error)
        assert text == expected, (label, text, expected)

    query("aggregate", """
        PRAGMA journal_mode=WAL;
        CREATE TABLE events(id INTEGER PRIMARY KEY, actor TEXT, score INTEGER);
        BEGIN IMMEDIATE;
        WITH RECURSIVE seq(i) AS (VALUES(0) UNION ALL SELECT i+1 FROM seq WHERE i<1023)
        INSERT INTO events SELECT i, CASE i%3 WHEN 0 THEN 'София' WHEN 1 THEN '京都' ELSE 'Δοκιμή' END,
            (i*37+11)%997 FROM seq;
        CREATE UNIQUE INDEX by_name ON events(actor,id);
        COMMIT;
        SELECT actor,count(*),sum(score) FROM events GROUP BY actor ORDER BY actor;
        PRAGMA integrity_check;
    """, aggregate)
    query("rollback", """
        BEGIN IMMEDIATE;
        UPDATE events SET score = -1;
        INSERT INTO events VALUES(1,'duplicate',1);
        COMMIT;
    """, error="UNIQUE constraint failed: events.id")
    # Keep one transaction open while two independent Windows processes
    # access the database. Two owned files provide bounded synchronization.
    writer = subprocess.Popen([*cmd, """
        BEGIN IMMEDIATE;
        INSERT INTO events VALUES(7000,'writer',9001);
        SELECT writefile('signal.ready','writer');
        WITH RECURSIVE ticks(i) AS (
          VALUES(0) UNION ALL SELECT i+1 FROM ticks
          WHERE i < 250000 AND readfile('signal.go') IS NULL
        ) SELECT max(i) FROM ticks;
        COMMIT;
    """], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    try:
        until = time.monotonic() + 15
        while not (prefix / "signal.ready").is_file() and writer.poll() is None and time.monotonic() < until:
            time.sleep(.005)
        assert writer.poll() is None and (prefix / "signal.ready").exists(), "writer did not reach transaction"
        assert database.with_name(database.name+"-wal").exists()
        query("reader snapshot", "SELECT count(*) FROM events WHERE id=7000;", "0\n")
        query("competing writer", "BEGIN IMMEDIATE; DELETE FROM events; COMMIT;", error="database is locked")
        assert writer.poll() is None, "writer exited before release"
    finally:
        (prefix / "signal.go").write_bytes(b"commit")
        try:
            stdout, stderr = writer.communicate(timeout=20)
        except subprocess.TimeoutExpired:
            writer.kill()
            writer.communicate()
            raise
    state = inspect("writer", writer.returncode, stdout, stderr).splitlines()
    assert len(state) == 2 and state[0] == "6" and 0 <= int(state[1]) < 250000, state
    query("reopen", """
        SELECT count(*),sum(score) FROM events;
        PRAGMA wal_checkpoint(TRUNCATE);
        PRAGMA integrity_check;
    """, f"1025|{sum(r[2] for r in rows)+9001}\n0|0|0\nok\n")

    # Open only after the guest connections close. Darwin and guest locks
    # are independent, so host access never participates in contention.
    native = sqlite3.connect(database)
    try:
        assert native.execute("pragma integrity_check").fetchall() == [("ok",)]
        assert native.execute("select * from events order by id").fetchall() == rows + [(7000, "writer", 9001)]
        native.execute("insert into events values (7001,'macOS',42)")
        native.commit()
    finally:
        native.close()
    query("native to Windows", "SELECT actor,score FROM events WHERE id=7001;", "macOS|42\n")
    print(f"SQLite 3.55.0 {args.engine} WAL and rollback, 1026 rows, "
          f"{1000*(time.perf_counter()-start):.2f} ms", totals)
