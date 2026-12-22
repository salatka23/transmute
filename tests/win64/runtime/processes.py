"""A Windows parent and child on independent native hosts, using only guest pipes."""
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

runner, launcher, child, detached, scratch = map(pathlib.Path, sys.argv[1:])
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        prefix = pathlib.Path(root)
        (prefix / "工具 box").mkdir()
        (prefix / "рабочая").mkdir()
        shutil.copyfile(child, prefix / "工具 box" / "потомок.exe")
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", mode, "--stats", "--wait-children", "--prefix", prefix, launcher],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=20,
        )
        assert run.returncode == 0, run
        assert run.stdout == b"pipes: ping / child-out / child-err, exit=badc0ffe\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["services"] >= 20, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} process+I/O wall_ms={(time.perf_counter() - start) * 1000:.2f}", run.stdout.decode().strip())

        def check_tree(report, count, nonzero, status):
            assert report["count"] == count and report["missing"] == report["fallback"] == 0, report
            assert report["nonzero"] == nonzero and report["first_nonzero"] == status, report
            assert bool(report["jit_instructions"]) == (mode == "jit"), report
            assert bool(report["interpreted"]) == (mode == "interp"), report

        check_tree(stats["children"], 4, 4, 13)
        app = prefix / "detached.exe"
        shutil.copyfile(detached, app)
        run = subprocess.run([runner, "--engine", mode, "--wait-children", "--stats", "--prefix", prefix, app],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
        assert not run.returncode and not run.stdout, run
        check_tree(json.loads(run.stderr)["children"], 2, 1, 0x80000042)
        assert (prefix / "result.txt").read_bytes() == b"grandchild"
