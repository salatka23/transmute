"""Per-stage DXBC constant buffers, dynamic VB writes, and padded texture updates."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"short VS constant buffer b3",
    2: b"mapped VS constant buffer b3",
    3: b"unbound PS constant buffer b1",
    4: b"constant buffer requires a full update",
    5: b"invalid UpdateSubresource region",
    6: b"short UpdateSubresource source pitch",
    7: b"UpdateSubresource requires an unmapped default resource",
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
            assert run.returncode == 0 and run.stdout == b"DXBC animated constants verified 12288 pixels\n", run
            assert stats["metal_draws"] == 4 and stats["metal_commands"] == 12, stats
            assert stats["readback_bytes"] == 64 * 48 * 4 * 4 and not stats["live_objects"], stats
            assert stats["metal_ns"] > 0 and not stats["exit_code"], stats
            print(f"{mode} frames=4 wall_ms={1000 * elapsed:.2f} metal_ns={stats['metal_ns']} "
                  f"completed_commands_per_second={12e9 / stats['metal_ns']:.1f}")
