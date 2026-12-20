"""Verify DXGI flip presentation, partial readback and resize atomicity."""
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
        assert run.returncode == 0 and run.stdout == b"DXGI flip verified 7 frames and 476 pixels\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["windows"] == 1, stats
        assert stats["metal_commands"] == 6 and stats["metal_ns"] > 0, stats
        # Three full 10x6 images, two readbacks of physical buffers,
        # two 7x4 images, then only the 16 + 12 newly painted texels.
        assert stats["presents"] == 7, stats
        assert stats["readback_bytes"] == 4 * (5*60 + 2*28 + 16 + 12), stats
        assert stats["live_objects"] == 0 and not stats["fallback"] and not stats["exceptions"], stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["interpreted"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        ops = stats["jit_instructions"] + stats["interpreted"]
        print(f"{mode} ops={ops} wall_ms={1000 * elapsed:.2f} presents={stats['presents']} "
              f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
