"""Verify real guest dispatch forwarding and conversions."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

expected = str((1 << 64) - 1).encode("utf-16-le")

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        before = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.monotonic()-before)*1000
        if run.returncode:
            raise SystemExit(f"dispatch {engine} line={run.returncode} {run.stderr[-240:]!r}")
        assert run.stdout == expected, run.stdout
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        assert stats["callbacks"] >= 10 and stats["services"] >= 30, stats
        print(f"dispatch {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['callbacks']} callbacks, {stats['jit_instructions']} JIT ops, "
              f"{stats['interpreted']} interpreted, no fallback")
