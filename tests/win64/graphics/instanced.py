"""One three-stream grid with indexed and array draws, then invalid fetches."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"requires vertex stream 31",
    2: b"instance fetch outside Metal buffer",
    3: b"vertex input slot out of range",
    4: b"indexed vertex out of range",
    5: b"vertex fetch outside Metal buffer",
    6: b"instance fetch outside Metal buffer",
    7: b"requires a vertex buffer",
    8: b"invalid Metal vertex stream",
}
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        for case in (0, 9, *errors):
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
            assert stats["translated_shaders"] == 2, stats
            if case in errors:
                assert run.returncode == 125 and not run.stdout and errors[case] in run.stderr, run
                assert not any(stats[k] for k in ("metal_draws", "metal_commands", "readback_bytes")), stats
                continue
            assert run.returncode == 0 and run.stdout == b"D3D11 instancing verified 8192 pixels\n", run
            assert stats["metal_draws"] == 3 and stats["metal_commands"] == 6, stats
            assert stats["readback_bytes"] == 2 * 64 * 64 * 4 and not stats["live_objects"], stats
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["exit_code"], stats
            ops = stats["jit_instructions"] + stats["interpreted"]
            print(f"{mode} packed={case == 9} draws=3 instances=20 ops={ops} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} completed_commands_per_second={6e9 / stats['metal_ns']:.1f}")
