"""Check Win64 longjmp and RtlRestoreContext with independently encoded register values."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch = map(Path, sys.argv[1:])
# Each framed jump crosses the inner cleanup. A callback also traverses
# InitOnceExecuteOnce, and a frameless jump must bypass the handler.
callbacks = [1, 1, 0, 1, 2, 0]
for case, count in enumerate(callbacks):
    cpus = []
    for mode in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            run = subprocess.run([runner, "--engine", mode, "--prefix", root, "--stats", "--arg", str(case),
                                  "--limit", "50000", fixture], timeout=10, capture_output=True)
            assert not run.stdout, run
            stats = json.loads(run.stderr.splitlines()[0])
            if case == 5:
                assert run.returncode == 125 and stats["exit_code"] is None, run
                assert b"invalid AMD64 jump buffer" in run.stderr, run
            else:
                assert not run.returncode and stats["exit_code"] == 0, run
                assert stats["cpu"]["mxcsr"] == 0x3f80 and stats["cpu"]["x87"]["control"] == 0x77f
            assert not stats["fallback"] and not stats["exceptions"], stats
            assert stats["callbacks"] == count, stats
            assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
            assert bool(stats["interpreted"]) == (mode == "interp"), stats
            cpus.append(stats["cpu"])
            print(f"jump {case} {mode} returned {run.returncode}, {stats['callbacks']} callbacks, "
                  f"{stats['jit_instructions']} translated, {stats['interpreted']} interpreted, no fallback")
    assert cpus[0] == cpus[1], cpus
