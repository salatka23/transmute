"""Prove Metal frames reach only the owned guest's hidden AppKit surface."""
from itertools import product
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for mode, srgb in product(("interp", "jit"), (0, 1)):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", mode, "--stats", "--prefix", root, "--arg", str(srgb), fixture],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=30, env=env,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0 and run.stdout == b"DXGI offscreen swap chain OK\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["windows"] == 1, stats
        assert stats["metal_commands"] == 4 and stats["metal_ns"] > 0, stats
        assert stats["presents"] == 4 and stats["readback_bytes"] == 4 * (8*6*2 + 4*3 + 10*7), stats
        assert stats["live_objects"] == 0 and not stats["fallback"], stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["interpreted"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} srgb={srgb} wall_ms={1000 * elapsed:.2f} presents={stats['presents']} "
              f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
