"""Register an owned in-process server, then reopen the same registry from a fresh process."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

runner, client, server, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        drive = Path(root) / "drive"
        plugins = drive / "Com"
        plugins.mkdir(parents=True)
        shutil.copyfile(server, plugins / "counter.dll")
        for state in ("fresh", "saved"):
            before = time.monotonic()
            run = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats", client],
                                 stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
            elapsed = (time.monotonic()-before)*1000
            if run.returncode:
                raise SystemExit(f"COM {state} {engine} line={run.returncode} {run.stderr[-240:]!r}")
            # The outer object's bias is inner(5), where inner(x) = 3*x+1.
            expected = bytes(f"{state}: {5*11+16} {5*19+16} {3*14+1}\n", "ascii")
            assert run.stdout == expected, run.stdout
            stats = json.loads(run.stderr)
            assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
            assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
            assert bool(stats["interpreted"]) == (engine == "interp"), stats
            assert stats["workers"] == 1 and stats["callbacks"] >= 20, stats
            print(f"COM {state} {engine} {elapsed:.2f} ms, {stats['services']} services, "
                  f"{stats['callbacks']} callbacks, {stats['jit_instructions']} JIT ops, "
                  f"{stats['interpreted']} interpreted, no fallback")
