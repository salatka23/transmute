"""A recognized Win32 name cannot cross the wrong static import module."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

runner, image, scratch = map(Path, sys.argv[1:])
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        run = subprocess.run([runner, "--engine", mode, "--stats", "--prefix", root,
                              "--arg", "1", image], capture_output=True, timeout=15)
        assert not run.stdout and run.returncode == 125, run
        stats, error = run.stderr.splitlines()
        assert json.loads(stats)["exit_code"] is None, stats
        assert b"user32.dll!GetTickCount" in error, error
