"""Bracket the four real-time calls and check the PE's independent calendar assertions."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        before = int(time.time())
        start = time.perf_counter()
        run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.perf_counter()-start)*1000
        after = int(time.time())
        if run.returncode:
            raise SystemExit(f"CRT time {engine} exit={run.returncode} {run.stderr[-260:]!r}")
        tag, *values = run.stdout.split()
        assert tag == b"UTC" and len(values) == 4 and run.stdout.endswith(b"\r\n"), run.stdout
        assert all(before <= int(x) <= after for x in values), (before, values, after)
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert stats["workers"] == 1
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        print(f"CRT time {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
