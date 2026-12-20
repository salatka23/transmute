"""Layered D32_FLOAT with clipped, reversed, two-sided and depth-disabled passes."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"color and depth target sizes differ",
    2: b"D32_FLOAT only supports clearing depth",
    3: b"multiple scissors unsupported",
    4: b"inverted scissor rectangle",
    5: b"needs a complete triangle-list pipeline",
}
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        for case in (0, *errors):
            start = time.perf_counter()
            run = subprocess.run(
                [runner, "--engine", mode, "--stats", "--prefix", root, "--arg", str(case), fixture],
                stdin=subprocess.DEVNULL, capture_output=True, timeout=30, env=env,
            )
            elapsed = time.perf_counter() - start
            stats = json.loads(run.stderr.splitlines()[0])
            assert not stats["fallback"] and not stats["windows"] and not stats["presents"], stats
            if mode == "jit":
                assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["interpreted"], stats
            else:
                assert stats["interpreted"] and not stats["jit_instructions"], stats
            assert stats["translated_shaders"] == 2, stats
            if case in errors:
                assert run.returncode == 125 and not run.stdout and errors[case] in run.stderr, run
                assert not any(stats[k] for k in ("metal_draws", "metal_commands", "readback_bytes")), stats
                continue
            assert run.returncode == 0 and run.stdout == b"D3D11 depth and raster verified 3072 pixels\n", run
            assert stats["metal_draws"] == 13 and stats["metal_commands"] == 17, stats
            assert stats["readback_bytes"] == 48 * 32 * 4 * 2 and not stats["live_objects"], stats
            assert stats["metal_ns"] > 0 and not stats["exit_code"], stats
            print(f"{mode} draws=13 wall_ms={1000 * elapsed:.2f} metal_ns={stats['metal_ns']} "
                  f"completed_commands_per_second={17e9 / stats['metal_ns']:.1f}")
