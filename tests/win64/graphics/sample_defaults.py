"""Null sampler and resource behavior from Microsoft's public API contracts.

https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/sample--sm4---asm-
https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/sample-l--sm4---asm-
https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-pssetsamplers
https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-vssetsamplers
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
# shaders, draws, dispatches, commands, readback bytes
cases = {
    0: (2, 1, 0, 2, 64),    # unbound PS t127
    1: (2, 1, 0, 2, 64),    # unbound VS t127
    2: (3, 3, 0, 6, 192),   # default PS s15
    3: (3, 3, 0, 6, 192),   # default VS s15
    4: (4, 3, 0, 6, 192),   # null 2D array, cube and cube array
    5: (2, 2, 0, 4, 128),   # implicit gradients
}
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        total_ops = total_ns = 0
        start = time.perf_counter()
        for case, expected in cases.items():
            run = subprocess.run(
                [runner, "--engine", mode, "--stats", "--prefix", home, "--arg", str(case), fixture],
                stdin=subprocess.DEVNULL, capture_output=True, timeout=30, env=env,
            )
            assert run.returncode == 0 and run.stdout == b"DXBC null inputs verified\n", run
            stats = json.loads(run.stderr)
            assert not stats["fallback"] and not stats["windows"] and not stats["presents"], stats
            if mode == "jit":
                assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["interpreted"], stats
            else:
                assert stats["interpreted"] and not stats["jit_instructions"], stats
            actual = tuple(stats[k] for k in ("translated_shaders", "metal_draws", "metal_dispatches",
                                              "metal_commands", "readback_bytes"))
            assert actual == expected, (case, actual, expected)
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["live_objects"], stats
            total_ops += stats["jit_instructions"] + stats["interpreted"]
            total_ns += stats["metal_ns"]
        elapsed = time.perf_counter() - start
        print(f"{mode} draws=13 pixels=208 ops={total_ops} wall_ms={1000 * elapsed:.2f} "
              f"metal_ns={total_ns} readback_bytes={sum(v[-1] for v in cases.values())}")
