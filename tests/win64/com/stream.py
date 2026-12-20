"""Verify a guest IStream, clone lifetime, reentrant writes and exact storage."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        before = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.monotonic()-before)*1000
        if run.returncode:
            raise SystemExit(f"stream {engine} line={run.returncode} {run.stderr[-240:]!r}")
        assert run.stdout == bytes.fromhex("aa55ffeecc770000000081db"), run.stdout
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        assert stats["callbacks"] >= 4 and stats["services"] >= 30, stats
        print(f"stream {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['callbacks']} callbacks, {stats['jit_instructions']} JIT ops, "
              f"{stats['interpreted']} interpreted, no fallback")
