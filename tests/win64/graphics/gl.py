"""Check a guest OpenGL framebuffer and its vertically flipped GDI presentation."""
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
        assert run.returncode == 0 and run.stdout == b"WGL triangle, swap and lists verified 9216 pixels\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert stats["windows"] == stats["workers"] == 1 and stats["services"] > 3072, stats
        assert (stats["jit_instructions"] > 0) == (mode == "jit"), stats
        assert (stats["interpreted"] > 0) == (mode == "interp"), stats
        print(f"{mode} elapsed_ms={elapsed:.2f} pixels=9216 instructions="
              f"{stats['jit_instructions'] + stats['interpreted']} services={stats['services']}")
