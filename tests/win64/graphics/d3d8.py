"""Direct3D 8 known-answer rendering in an owned PE on both engines."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", mode, "--stats", "--prefix", root, fixture],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=30,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0 and run.stdout == b"D3D8 verified 3072 pixels and 4 mip levels\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["metal_ns"] > 0, stats
        # Two fixed-function and three shader draws, one of them hidden, and four mip levels.
        assert stats["metal_draws"] == 9 and stats["presents"] == 1, stats
        assert stats["live_objects"] == 0, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} wall_ms={1000 * elapsed:.2f} metal_commands={stats['metal_commands']} "
              f"draws={stats['metal_draws']} shaders={stats['translated_shaders']} metal_ns={stats['metal_ns']}")
