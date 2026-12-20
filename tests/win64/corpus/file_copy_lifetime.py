"""Check nested termination and exception paths against the prefix on disk."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
source = bytes(range(256)) * 1024
for engine in ("jit", "interp"):
    for abort in (False, True):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            drive = Path(root)
            (drive / "source").write_bytes(source)
            started = time.monotonic()
            run = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats", fixture,
                                  "#x" if abort else "#catch"],
                                 stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
            elapsed = (time.monotonic()-started)*1000
            if run.returncode != (61 if abort else 0):
                raise SystemExit(f"file_copy_lifetime {engine} abort={abort} status={run.returncode} "
                                 f"{run.stderr[-300:]!r}")
            assert not run.stdout
            assert not (drive / "outer").exists() and not (drive / "nested").exists()
            assert (drive / "source").read_bytes() == source
            if abort:
                assert not (drive / "after").exists()
            else:
                assert (drive / "after").read_bytes() == source
            stats = json.loads(run.stderr)
            assert stats["exit_code"] == run.returncode and not stats["fallback"], stats
            assert stats["exceptions"] == int(not abort) and stats["callbacks"] >= 4, stats
            assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
            assert bool(stats["interpreted"]) == (engine == "interp"), stats
            print(f"copy_lifetime {engine} exit={run.returncode} {elapsed:.2f} ms, "
                  f"{stats['callbacks']} callbacks, {stats['exceptions']} exceptions, no fallback")
