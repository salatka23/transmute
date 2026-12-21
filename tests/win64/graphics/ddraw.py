"""DirectDraw in a window and in full screen, in an owned PE on both engines."""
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
        assert run.returncode == 0 and run.stdout == b"DirectDraw verified 11768 pixels\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["live_objects"] == 0, stats
        # One blit to the window, and two flips and the palette changes of each mode.
        assert stats["presents"] >= 5, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} wall_ms={1000 * elapsed:.2f} presents={stats['presents']}")
