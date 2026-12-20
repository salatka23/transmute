"""Check object and namespace lifetimes independently on the disposable prefix."""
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
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.perf_counter()-then)*1000
        if run.returncode:
            raise SystemExit(f"file lifetime {engine} exit={run.returncode} {run.stderr[-370:]!r}")
        drive = Path(root)
        assert not run.stdout
        assert {file.name for file in (drive / "dest").iterdir()} == {"result-雪.bin"}
        assert (drive / "dest/result-雪.bin").read_bytes() == b"source"
        assert (drive / "again").read_bytes() == b"new"
        for path in ("original.tmp", "old", "gone", "scratch", "empty", "denied"):
            assert not (drive / path).exists(), path
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        print(f"file_lifetime {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
