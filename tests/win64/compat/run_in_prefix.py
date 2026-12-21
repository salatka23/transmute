"""Copy a fixture into a fresh prefix as C:\\NAME and run it with both engines."""
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

runner, fixture, name, expected = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3], sys.argv[4]
for engine in ("interp", "jit"):
    with tempfile.TemporaryDirectory() as root:
        prefix = Path(root) / "drive"
        prefix.mkdir()
        shutil.copyfile(fixture, prefix / name)
        run = subprocess.run([runner, "--engine", engine, "--stats", "--wait-children", "--prefix", prefix,
                              "--cwd", "C:\\", prefix / name], capture_output=True, timeout=60)
        assert run.returncode == 0, (engine, run.returncode, run.stderr[-600:])
        assert run.stdout.decode() == expected + "\n", (engine, run.stdout)
        stats = json.loads(run.stderr.splitlines()[-1])
        assert stats["fallback"] == 0, stats
        print(engine, "ok")
