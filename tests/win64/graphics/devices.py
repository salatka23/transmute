"""Check offscreen input/audio device APIs and in-memory icon resources."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch = map(Path, sys.argv[1:])
with tempfile.TemporaryDirectory(dir=scratch) as root:
    home = str(Path(root).resolve())
    env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
    for mode in ("jit", "interp"):
        run = subprocess.run(
            [runner, "--engine", mode, "--stats", "--prefix", Path(root)/mode, fixture],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=15, env=env,
        )
        assert run.returncode == 0 and run.stdout == (
            b"input, audio, MMCSS, certificate, raw input, font and icon resources verified 32 pixels\n"), run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert (stats["jit_instructions"] > 0) == (mode == "jit"), stats
        assert (stats["interpreted"] > 0) == (mode == "interp"), stats
        print(f"{mode} services={stats['services']}")
