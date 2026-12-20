"""SV_VertexID, SV_InstanceID, PS SV_Position and integer texture.Load."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"vertex shader requires an input layout",
    2: b"texture dimension mismatch",
    3: b"unbound PS constant buffer b0",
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
            assert stats["translated_shaders"] == 6, stats
            if case in errors:
                assert run.returncode == 125 and not run.stdout and errors[case] in run.stderr, run
                assert not any(stats[k] for k in ("metal_draws", "metal_commands", "readback_bytes")), stats
                continue
            assert run.returncode == 0 and run.stdout == b"DXBC procedural and mixed inputs verified 660 pixels\n", run
            assert stats["metal_draws"] == 11 and stats["metal_commands"] == 25, stats
            assert stats["metal_indirect_draws"] == 1, stats
            assert stats["readback_bytes"] == 660 * 4 and not stats["live_objects"], stats
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["exit_code"], stats
            ops = stats["jit_instructions"] + stats["interpreted"]
            print(f"{mode} draws=11 ops={ops} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
