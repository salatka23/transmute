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
        # The child reports the grandchild PID it observed. Independently
        # verify that none of the process or thread identifiers collide.
        records = list(struct.iter_unpack("<4I", run.stdout))
        assert len(records) == 4, records
        assert records[0][0] % 4 == 0 and records[1][1] == records[2][0], records
        assert [r[1] for r in records] == [0, records[2][0], 0, 0], records
        ids = [v for pid, _, primary, worker in records for v in (pid, primary, worker)]
        assert len(set(ids)) == 12 and not set(ids) & {0, 0xffffffff}, records
        stats = json.loads(run.stderr)
        children = stats["children"]
        assert children["count"] == 3 and not children["nonzero"] and not children["missing"], children
        for report in stats, children:
            assert not report["fallback"], report
            assert bool(report["jit_instructions"]) == (engine == "jit"), report
            assert bool(report["interpreted"]) == (engine == "interp"), report
        print(f"process_ids {engine} {elapsed:.2f} ms, four PIDs and eight TIDs {ids}, "
              f"{stats['jit_instructions']+children['jit_instructions']} JIT ops, no fallback")
