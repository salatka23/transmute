"""Compare-then-filter and sampler contracts.
https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/sample-c--sm4---asm-
https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/sample-c-lz--sm4---asm-
https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/dcl-sampler
"""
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
        for case in (0, 1, 2):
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
            if case:
                reason = b"expected comparison sampler s15" if case == 1 else b"expected depth texture t127"
                assert run.returncode == 125 and not run.stdout and reason in run.stderr, run
                assert not stats["metal_commands"] and not stats["readback_bytes"], stats
                continue
            assert run.returncode == 0 and run.stdout == b"DXBC PCF verified 72 float4s\n", run
            assert stats["translated_shaders"] == 5 and stats["metal_draws"] == 19, stats
            assert stats["metal_commands"] == 38 and stats["readback_bytes"] == 1152, stats
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["live_objects"], stats
            ops = stats["jit_instructions"] + stats["interpreted"]
            print(f"{mode} draws=19 pixels=72 ops={ops} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
