"""Structured and raw DXBC buffer operations and GPU-generated arguments."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"incompatible compute SRV t2",
    2: b"incompatible compute UAV u3",
    3: b"incompatible compute SRV t1",
    4: b"incompatible compute UAV u3",
    5: b"indirect dispatch buffer bound for writing",
}
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        for case in (0, *errors):
            start = time.perf_counter()
            run = subprocess.run(
                [runner, "--engine", mode, "--stats", "--prefix", home, "--arg", str(case), fixture],
                stdin=subprocess.DEVNULL, capture_output=True, timeout=30, env=env,
            )
            elapsed = time.perf_counter() - start
            stats = json.loads(run.stderr.splitlines()[0])
            assert not stats["fallback"] and not stats["windows"] and not stats["presents"], stats
            if mode == "jit":
                assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["interpreted"], stats
            else:
                assert stats["interpreted"] and not stats["jit_instructions"], stats
            assert stats["translated_shaders"] == 3, stats
            if case in errors:
                assert run.returncode == 125 and not run.stdout and errors[case] in run.stderr, run
                assert not any(stats[k] for k in ("metal_draws", "metal_dispatches", "metal_commands", "readback_bytes")), stats
                continue
            assert run.returncode == 0 and run.stdout == b"DXBC structured and raw dispatch verified 832 bytes\n", run
            assert stats["metal_draws"] == 0 and stats["metal_commands"] == 8, stats
            assert stats["metal_dispatches"] == 4, stats
            assert stats["readback_bytes"] == 832 and not stats["live_objects"], stats
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["exit_code"], stats
            ops = stats["jit_instructions"] + stats["interpreted"]
            print(f"{mode} dispatches=4 ops={ops} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
