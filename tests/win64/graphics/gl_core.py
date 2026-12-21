"""Check an OpenGL 3.3 core-profile guest and its GDI presentation."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from host_gl import require_accelerated_gl

require_accelerated_gl()

runner, fixture, scratch = map(Path, sys.argv[1:])
with tempfile.TemporaryDirectory(dir=scratch) as root:
    home = str(Path(root).resolve())
    env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
    for mode in ("jit", "interp"):
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", mode, "--stats", "--prefix", Path(root)/mode, fixture],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=15, env=env,
        )
        elapsed = (time.perf_counter() - start) * 1000
        assert run.returncode == 0 and run.stdout == b"core profile shaders, instancing, mapping, FBO blit and swap verified 6144 pixels\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert stats["windows"] == 1 and stats["services"] > 6144, stats
        assert (stats["jit_instructions"] > 0) == (mode == "jit"), stats
        assert (stats["interpreted"] > 0) == (mode == "interp"), stats
        print(f"{mode} elapsed_ms={elapsed:.2f} pixels=6144 instructions="
              f"{stats['jit_instructions'] + stats['interpreted']} services={stats['services']}")
