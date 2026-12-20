"""One Windows parent tests snapshots plus inherited, explicit and empty child environments."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        base = Path(root)
        prefix = base / "drive"
        prefix.mkdir()
        shutil.copyfile(fixture, prefix / "child.exe")
        start = time.perf_counter()
        run = subprocess.run(
            [runner.resolve(), "--engine", mode, "--stats", "--prefix", prefix,
             "--env", "GUEST_OVERRIDE=親 Ω", fixture],
            env={"PATH": "/host-canary", "HOME": str(base.resolve()), "ONLY_HOST_CANARY": "hidden"},
            stdin=subprocess.DEVNULL, capture_output=True, timeout=30,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0 and run.stdout == b"environment inherited, Unicode, ANSI, empty\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["services"] >= 32, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} environment wall_ms={1000 * elapsed:.2f}", run.stdout.decode().strip())
