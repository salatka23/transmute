"""Registry writes, lookups and deletions must survive separate runner processes."""
import json
import pathlib
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(pathlib.Path, sys.argv[1:])
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        base = pathlib.Path(root)
        prefix, separate = base / "drive", base / "other"
        for target, phase, expected in (
            (prefix, 1, b"created UTF-16 and QWORD\n"),
            (separate, 3, b"key absent\n"),
            (prefix, 2, b"reopened, verified and deleted\n"),
            (prefix, 3, b"key absent\n"),
        ):
            start = time.perf_counter()
            run = subprocess.run(
                [runner, "--engine", mode, "--prefix", target, "--stats",
                 "--arg", str(phase), fixture],
                stdin=subprocess.DEVNULL, capture_output=True, timeout=10,
            )
            elapsed = time.perf_counter() - start
            assert run.returncode == 0 and run.stdout == expected, run
            stats = json.loads(run.stderr)
            assert not stats["exit_code"] and stats["services"] >= 4, stats
            if mode == "jit":
                assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
            else:
                assert stats["interpreted"] and not stats["jit_instructions"], stats
            # A new prefix receives the standard Windows folders. Registry
            # storage itself must stay inside the private state directory.
            layout = {"Users", "ProgramData", "Program Files", "Program Files (x86)", "Temp", "Windows"}
            assert {p.name for p in target.iterdir()} - layout == {".transmute"}
            print(f"{mode} {target.name} phase={phase} wall_ms={1000 * elapsed:.2f}", run.stdout.decode().strip())
