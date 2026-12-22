"""Direct3D 7 drawing to DirectDraw surfaces, in an owned PE on both engines."""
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
            stdin=subprocess.DEVNULL, capture_output=True, timeout=60,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0 and run.stdout == b"Direct3D 7 verified 12288 pixels\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["live_objects"] == 0, stats
        assert stats["presents"] and stats["metal_draws"] >= 7 and stats["readback_bytes"], stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} wall_ms={1000 * elapsed:.2f} draws={stats['metal_draws']}")
