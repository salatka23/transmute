"""Both engines must reach Metal, with exact pixel checks performed by the PE."""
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
        assert run.returncode == 0 and run.stdout == b"D3D11 Metal verified 2812 pixels in RGBA8 and BGRA8\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["metal_commands"] == 8 and stats["metal_ns"] > 0, stats
        assert stats["readback_bytes"] == 37 * 19 * 4 * 4 and stats["live_objects"] == 0, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} wall_ms={1000 * elapsed:.2f} metal_commands={stats['metal_commands']} "
              f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
