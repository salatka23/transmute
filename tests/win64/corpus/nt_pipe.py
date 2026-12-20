"""Prove native calls and Win32 endpoints share only this guest's byte pipes."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        drive = Path(root) / "drive"
        drive.mkdir()
        (drive / "not-a-pipe").write_bytes(b"untouched")
        started = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.monotonic()-started)*1000
        if run.returncode:
            raise SystemExit(f"nt_pipe {engine} line={run.returncode} {run.stderr[-200:]!r}")
        assert not run.stdout and (drive / "not-a-pipe").read_bytes() == b"untouched"
        assert not (drive / "forbidden").exists() and not (Path(root) / "forbidden").exists()
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        print(f"nt_pipe {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
