"""Exact textured samples, repeated command batches and pre-submit failures."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"index fetch outside Metal buffer",
    2: b"indexed vertex out of range",
    3: b"vertex fetch outside Metal buffer",
    4: b"unbound pixel sampler s1",
}
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        for case in (0, *errors, 5):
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
            assert run.returncode == 0 and run.stdout == b"D3D11 indexed texture verified 9216 pixels\n", run
            draws = 48 if case == 5 else 3
            assert stats["metal_draws"] == draws and stats["metal_commands"] == draws + 6, stats
            assert stats["readback_bytes"] == 64 * 48 * 4 * 3 and not stats["live_objects"], stats
            assert stats["metal_ns"] > 0 and not stats["exit_code"], stats
            # This includes command completion for the clears and copies and
            # excludes app launch, bytecode translation and pipeline creation.
            rate = stats["metal_commands"] * 1e9 / stats["metal_ns"]
            print(f"{mode} draws={draws} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} completed_commands_per_second={rate:.1f}")
