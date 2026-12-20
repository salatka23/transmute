"""Reopen an owned process and verify independent identifiers in a real x64 process tree."""
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        exe = Path(root) / "pids.exe"
        shutil.copyfile(fixture, exe)
        then = time.perf_counter()
        run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", "--wait-children", exe],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=25)
        elapsed = (time.perf_counter()-then)*1000
        assert run.returncode == 0, (run.returncode, run.stderr[-1200:])
        # Root 1. Its first two children append gamma(1)="1" and gamma(2)="010".
        # The grandchild is the first child of the first branch.
        ids = struct.unpack("<6I", run.stdout)
        assert ids == (3, 7, 7, 0, 10, 0), ids
        stats = json.loads(run.stderr)
        children = stats["children"]
        assert children["count"] == 3 and not children["nonzero"] and not children["missing"], children
        for report in stats, children:
            assert not report["fallback"], report
            assert bool(report["jit_instructions"]) == (engine == "jit"), report
            assert bool(report["interpreted"]) == (engine == "interp"), report
        print(f"process_ids {engine} {elapsed:.2f} ms, child/grandchild/sibling {ids[0], ids[2], ids[4]}, "
              f"{stats['jit_instructions']+children['jit_instructions']} JIT ops, no fallback")
