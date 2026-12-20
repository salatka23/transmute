"""Check public x64 CRT streams against independently prepared host files."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(prefix="wide-streams-", dir=scratch) as work:
        host = Path(work)
        prefix = host / "drive"
        temp = prefix / "Temp"
        temp.mkdir(parents=True)
        seed = temp / "данни-猫.bin"
        seed.write_bytes(bytes((0, 13, 10, 26, 255, 90)))
        os.utime(seed, (1700000000, 1700000000))
        sentinel = host / "outside.bin"
        sentinel.write_bytes(b"untouched")
        (temp / "escape.bin").symlink_to(sentinel.resolve())
        start = time.perf_counter()
        run = subprocess.run([runner.resolve(), "--engine", mode, "--prefix", prefix.resolve(), "--stats",
                              fixture.resolve()], cwd=host, stdin=subprocess.DEVNULL,
                             capture_output=True, timeout=10)
        ms = 1000 * (time.perf_counter() - start)
        errors, sep, metrics = run.stderr.rpartition(b'{"host":')
        if run.returncode or not sep:
            raise SystemExit(f"{mode} expected guest exit 0, got {run.returncode}, {run.stderr[-1024:]!r}")
        stats = json.loads(sep + metrics)
        if (stats["exit_code"] or stats["host"] != "arm64" or stats["fallback"] or stats["exceptions"] or
                bool(stats["jit_instructions"]) != (mode == "jit") or bool(stats["interpreted"]) != (mode == "interp")):
            raise SystemExit(f"{mode} invalid engine counters {stats}")
        expected = {"stdout": b"stdout:42 ok\r\n", "stderr": b"stderr:0071\r\n",
                    "input": b"\x00\r\n\x1a\xffZ", "binary": b"01XY45!?", "outside": b"untouched",
                    "text": b"line -12\r\ndone\r\n"}
        actual = {"stdout": run.stdout, "stderr": errors, "input": seed.read_bytes(),
                  "binary": (temp / "резултат-猫.bin").read_bytes(), "outside": sentinel.read_bytes(),
                  "text": (temp / "γραμμή.txt").read_bytes()}
        if actual != expected:
            raise SystemExit(f"{mode} file and stream mismatch {actual!r}")
        ops = stats["jit_instructions"] + stats["interpreted"]
        print(f"wide streams {mode} {ms:.2f} ms, {ops} instructions, {stats['services']} services, zero fallback")
