"""Check the real files and strict translation independently of the notification data."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        then = time.perf_counter()
        run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
        elapsed = (time.perf_counter()-then)*1000
        if run.returncode:
            raise SystemExit(f"directory changes {engine} line={run.returncode} {run.stderr[-550:]!r}")
        folder = Path(root) / "folder"
        assert not run.stdout
        assert {file.name: file.read_bytes() for file in folder.iterdir()} == {
            "named-Ω": b"hello", "overflow": b"", "async.txt": b""}
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        print(f"directory_changes {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
