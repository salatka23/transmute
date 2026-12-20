"""Run a freestanding COM client with independent binary and engine checks."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def verify(name, expected, *, callbacks=0, workers=None, setup=None):
    runner, fixture, scratch = map(Path, sys.argv[1:])
    for engine in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            if setup:
                root = setup(Path(root))
            before = time.monotonic()
            run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                                 stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
            elapsed = (time.monotonic() - before) * 1000
            label = f"{name} {engine}"
            if run.returncode:
                raise SystemExit(f"{label} fixture line or status {run.returncode}: "
                                 f"{run.stderr[:96]!r} ... {run.stderr[-240:]!r}")
            if callable(expected):
                expected(run.stdout)
            elif run.stdout != expected:
                raise SystemExit(f"{label} expected {expected!r}, got {run.stdout[:128]!r}")
            stats = json.loads(run.stderr)
            if (stats["exit_code"] or stats["fallback"] or stats["exceptions"] or
                    bool(stats["jit_instructions"]) != (engine == "jit") or
                    bool(stats["interpreted"]) != (engine == "interp") or
                    stats["callbacks"] < callbacks or stats["services"] < 30 or
                    (workers is not None and stats["workers"] != workers)):
                raise SystemExit(f"{label} unexpected execution counts {stats}")
            print(f"{label} {elapsed:.2f} ms, {stats['services']} services, "
                  f"{stats['callbacks']} callbacks, {stats['jit_instructions']} JIT ops, "
                  f"{stats['interpreted']} interpreted, no fallback")
