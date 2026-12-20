"""Verify CRT dispositions, thread scope, reentrant callbacks and process termination."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch = map(Path, sys.argv[1:])
outputs = [b"Guest CRT signals, reentry and exception filter OK\n", b"", b"abort callback\n", b"", b""]
for case, output in enumerate(outputs):
    cpus = []
    for mode in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            run = subprocess.run([runner, "--engine", mode, "--prefix", root, "--stats", "--arg", str(case),
                                  fixture], timeout=10, capture_output=True)
            expected = 0 if case == 0 else 3
            assert run.returncode == expected and run.stdout == output, (mode, case, run)
            stats = json.loads(run.stderr)
            assert stats["exit_code"] == expected and not stats["exceptions"], stats
            assert not stats["fallback"], stats
            assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
            assert bool(stats["interpreted"]) == (mode == "interp"), stats
            if case in (0, 4):
                assert stats["workers"] == 1, stats
            if case == 0:
                assert stats["callbacks"] == 7, stats
            cpus.append(stats["cpu"])
            print(f"CRT signals {case} {mode} returned {expected}, {stats['callbacks']} callbacks, "
                  f"{stats['jit_instructions']} translated, {stats['interpreted']} interpreted, no fallback")
    # A worker may stop the process at any instruction in the waiting thread.
    if case != 4:
        assert cpus[0] == cpus[1], cpus
