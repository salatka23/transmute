"""Verify SAFEARRAY bounds and column-major Automation payload."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import struct

expected = struct.pack("<6i", 100, 101, 110, 111, 120, 121)

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        before = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.monotonic()-before)*1000
        if run.returncode:
            raise SystemExit(f"safearray {engine} line={run.returncode} {run.stderr[-240:]!r}")
        assert run.stdout == expected, run.stdout
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        assert stats["services"] >= 30, stats
        print(f"safearray {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['callbacks']} callbacks, {stats['jit_instructions']} JIT ops, "
              f"{stats['interpreted']} interpreted, no fallback")
