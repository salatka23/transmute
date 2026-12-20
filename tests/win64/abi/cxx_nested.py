"""C++ catch object lifetime, rethrow, replacement and by-value copy."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch = map(Path, sys.argv[1:])
for case in range(3):
    cpus = []
    for mode in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            run = subprocess.run([runner, "--engine", mode, "--prefix", root, "--stats", "--arg", str(case),
                                  "--limit", "50000", fixture], timeout=10, capture_output=True)
            assert run.returncode == 0 and run.stdout == b"C++ nested lifetime OK\n", (mode, case, run)
            stats = json.loads(run.stderr)
            assert stats["exit_code"] == 0 and stats["exceptions"] == (1 if case == 2 else 2), stats
            assert not stats["fallback"] and stats["callbacks"] >= 5, stats
            assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
            assert bool(stats["interpreted"]) == (mode == "interp"), stats
            cpus.append(stats["cpu"])
            print(f"C++ case {case} {mode} returned 0, {stats['callbacks']} callbacks, "
                  f"{stats['jit_instructions']} translated, {stats['interpreted']} interpreted, no fallback")
    assert cpus[0] == cpus[1], cpus
