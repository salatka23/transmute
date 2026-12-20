"""Shader Model 5 branches, discard, occlusion and integer conditions."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", mode, "--stats", "--prefix", home, fixture],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=30, env=env,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0, run
        assert run.stdout == b"DXBC flow verified 374 pixels, 140 covered samples and 8 words\n", run
        stats = json.loads(run.stderr)
        assert not stats["fallback"] and not stats["windows"] and not stats["presents"], stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["interpreted"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        assert stats["translated_shaders"] == 4, stats
        assert stats["metal_draws"] == 2 and stats["metal_commands"] == 8, stats
        assert stats["metal_dispatches"] == 1 and stats["readback_bytes"] == 1528, stats
        assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["live_objects"], stats
        ops = stats["jit_instructions"] + stats["interpreted"]
        print(f"{mode} draws=2 dispatches=1 ops={ops} wall_ms={1000 * elapsed:.2f} "
              f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
