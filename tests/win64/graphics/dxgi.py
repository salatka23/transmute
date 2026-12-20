"""Verify DXGI enumeration, COM lifetimes and offscreen Metal presentation."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", mode, "--stats", "--prefix", root, fixture],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=30, env=env,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0 and run.stdout == b"DXGI adapter, COM identity and 96 pixels verified\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["windows"] == 1, stats
        assert stats["metal_commands"] == 1 and stats["metal_ns"] > 0, stats
        assert stats["presents"] == 1 and stats["readback_bytes"] == 4 * 12 * 8, stats
        assert stats["live_objects"] == 0 and not stats["fallback"] and not stats["exceptions"], stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["interpreted"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        ops = stats["jit_instructions"] + stats["interpreted"]
        print(f"{mode} ops={ops} wall_ms={1000 * elapsed:.2f} presents={stats['presents']} "
              f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
