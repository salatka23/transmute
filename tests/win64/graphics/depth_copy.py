"""Match copy-family and depth-subresource restrictions documented by Microsoft.
https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-copyresource
https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-copysubresourceregion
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
        for case in range(3):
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
                assert run.returncode == 125 and not run.stdout and b"depth copy requires" in run.stderr, run
                assert not stats["metal_commands"] and not stats["readback_bytes"], stats
                continue
            assert run.returncode == 0 and run.stdout == b"DXGI depth copies verified 41925 DWORDs\n", run
            assert stats["metal_commands"] == 12 and stats["readback_bytes"] == 65 * 129 * 4 * 5, stats
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["live_objects"], stats
            ops = stats["jit_instructions"] + stats["interpreted"]
            print(f"{mode} copies=10 words=41925 ops={ops} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
