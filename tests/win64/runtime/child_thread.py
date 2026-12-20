"""Verify independent thread and process wait registration and full exit codes."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for mode in ("jit", "interp"):
    for multiple in (0, 1):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            image = Path(root) / "child.exe"
            shutil.copyfile(fixture, image)
            start = time.monotonic()
            result = subprocess.run([runner, "--engine", mode, "--stats", "--prefix", root, "--wait-children",
                                     "--arg", str(multiple), image], capture_output=True, timeout=10)
            assert result.returncode == 0, (mode, multiple, result.returncode, result.stderr[:480])
            assert result.stdout == b"primary and process exited separately\n", result.stdout
            stats = json.loads(result.stderr)
            children = stats["children"]
            assert children["count"] == children["nonzero"] == 1 and not children["missing"], children
            assert children["first_nonzero"] == 0xFEDCBA72, children
            for report in (stats, children):
                assert bool(report["jit_instructions"]) == (mode == "jit"), report
                assert bool(report["interpreted"]) == (mode == "interp"), report
                assert not report["fallback"] and not report["exceptions"], report
            total = stats["jit_instructions"] + children["jit_instructions"]
            print(f"{mode} multiple={multiple} {(time.monotonic()-start)*1000:.2f} ms, "
                  f"{total} translated, primary 0x83450071, process 0xfedcba72, no fallback")
