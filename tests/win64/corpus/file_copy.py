"""Independently compare every byte, including cancellation and restart outcomes."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
source = bytes((73 * i + 19) & 255 for i in range(196745))
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        drive = Path(root)
        (drive / "input-雪.bin").write_bytes(source)
        (drive / "small.txt").write_bytes(b"nested")
        (drive / "guard.bin").write_bytes(b"preserved")
        (drive / "moved").mkdir()
        (drive / "moved/cancel.bin").write_bytes(b"unrelated")
        started = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.monotonic()-started)*1000
        if run.returncode:
            raise SystemExit(f"file_copy {engine} line={run.returncode} {run.stderr[-200:]!r}")
        assert not run.stdout
        for leaf in ("input-雪.bin", "complete.bin", "resume.bin", "quiet.bin", "protected.bin"):
            assert (drive / leaf).read_bytes() == source, leaf
        for leaf in ("cancel.bin", "flag.bin", "invalid.bin"):
            assert not (drive / leaf).exists(), leaf
        assert (drive / "moved/cancel.bin").read_bytes() == b"unrelated"
        assert (drive / "guard.bin").read_bytes() == b"preserved"
        assert (drive / "side.txt").read_bytes() == b"nested"
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        assert stats["callbacks"] >= 20, stats
        print(f"file_copy {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['callbacks']} callbacks, {stats['jit_instructions']} JIT ops, "
              f"{stats['interpreted']} interpreted, no fallback")
