"""Run a self-checking CRT fixture in both engines from inside its prefix.

usage: crt_extra.py RUNNER EXE SCRATCH EXPECTED_STDOUT
The image is installed as C:\\Apps\\<name>.exe so it can spawn itself. A
nonzero exit status is the source line of the failed check.
"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def main(runner, image, scratch, expected):
    image = Path(image)
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(prefix="prefix-", dir=scratch) as root:
            apps = Path(root) / "Apps"
            apps.mkdir()
            target = apps / image.name
            shutil.copy2(image, target)
            cmd = [runner, "--engine", engine, "--stats", "--prefix", root, str(target)]
            result = subprocess.run(cmd, capture_output=True, timeout=120, cwd=root,
                                    env=dict(os.environ, HOME=root, CFFIXED_USER_HOME=root))
            reports = [json.loads(line) for line in result.stderr.splitlines() if line.startswith(b"{")]
            if result.returncode or result.stdout != expected.encode().decode("unicode_escape").encode("latin1"):
                raise SystemExit(f"{engine}: exit {result.returncode} (failed check at line {result.returncode}) "
                                 f"stdout={result.stdout!r} stderr={result.stderr[-2000:]!r}")
            assert reports and reports[-1]["exit_code"] == 0, result.stderr
    print("ok")


if __name__ == "__main__":
    main(*sys.argv[1:5])
