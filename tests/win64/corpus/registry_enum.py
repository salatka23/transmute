"""Check class, spelling, length and registry lifetime across three Windows processes."""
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
        exe = Path(root) / "enum.exe"
        shutil.copyfile(fixture, exe)
        times = []
        operations = 0
        start = time.perf_counter()
        lower = time.time_ns() // 100 + 116444736000000000
        for first in (True, False):
            cmd = "enum.exe" if first else "enum.exe check"
            run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", "--wait-children",
                                  "--command-line", cmd, exe], stdin=subprocess.DEVNULL,
                                 capture_output=True, timeout=20)
            if run.returncode:
                raise SystemExit(f"registry {engine} {cmd} exit={run.returncode} {run.stderr[-480:]!r}")
            times.append(struct.unpack("<Q", run.stdout)[0])
            stats = json.loads(run.stderr)
            assert not stats["exit_code"] and not stats["exceptions"], stats
            reports = [stats]
            if first:
                children = stats["children"]
                assert children["count"] == 1 and not children["nonzero"] and not children["missing"], children
                reports.append(children)
            for report in reports:
                assert not report["fallback"], report
                assert bool(report["jit_instructions"]) == (engine == "jit"), report
                assert bool(report["interpreted"]) == (engine == "interp"), report
                operations += report["jit_instructions"] + report["interpreted"]
        upper = time.time_ns() // 100 + 116444736000000000
        assert lower <= times[0] == times[1] <= upper, (lower, times, upper)
        print(f"registry_enum {engine} {(time.perf_counter()-start)*1000:.2f} ms, "
              f"three processes, {operations} ops, no fallback")
