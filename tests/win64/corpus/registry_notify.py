"""A live parent receives one-shot notifications from its unmodified Windows child."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        exe = Path(root) / "notify.exe"
        shutil.copyfile(fixture, exe)
        then = time.perf_counter()
        run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", "--wait-children", exe],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=25)
        elapsed = (time.perf_counter()-then)*1000
        if run.returncode:
            raise SystemExit(f"registry notification {engine} exit={run.returncode} {run.stderr[-370:]!r}")
        assert run.stdout == b"name subtree direct rearm close thread agnostic\n", run.stdout
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["exceptions"] and stats["workers"] == 2, stats
        children = stats["children"]
        assert children["count"] == 1 and not children["nonzero"] and not children["missing"], children
        operations = 0
        for report in stats, children:
            assert not report["fallback"], report
            assert bool(report["jit_instructions"]) == (engine == "jit"), report
            assert bool(report["interpreted"]) == (engine == "interp"), report
            operations += report["jit_instructions"] + report["interpreted"]
        print(f"registry_notify {engine} {elapsed:.2f} ms, child plus two workers, {operations} ops, no fallback")
