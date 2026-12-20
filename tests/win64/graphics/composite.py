"""Check both the Metal back buffer and its hidden guest HWND after compositing."""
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
        assert run.returncode == 0 and run.stdout == b"DXGI textured blend verified 1536 pixels\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["live_objects"] and not stats["fallback"], stats
        assert stats["metal_draws"] == 4 and stats["translated_shaders"] == 2, stats
        assert stats["metal_commands"] == 8 and stats["metal_ns"] > 0, stats
        assert stats["windows"] == 1 and stats["presents"] == 2, stats
        assert stats["readback_bytes"] == 32 * 24 * 4 * 4, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["interpreted"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} wall_ms={1000 * elapsed:.2f} draws={stats['metal_draws']} "
              f"presents={stats['presents']} metal_ns={stats['metal_ns']} "
              f"completed_commands_per_second={8e9 / stats['metal_ns']:.1f}")
