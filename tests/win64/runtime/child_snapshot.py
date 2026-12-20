"""Verify independent launch, resume and virtual process image discovery."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    for mode in (0, 1, 2, 3):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            image = Path(root) / "parent.exe"
            shutil.copyfile(fixture, image)
            shutil.copyfile(fixture, Path(root) / "sub Ω.exe")
            start = time.monotonic()
            result = subprocess.run([runner, "--engine", engine, "--stats", "--prefix", root,
                                     "--wait-children", "--arg", str(mode), image],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=9)
            assert result.returncode == 0, (engine, mode, result.returncode, result.stderr[:380])
            assert result.stdout == b"suspended child image and snapshot OK\n", result.stdout
            info = json.loads(result.stderr)
            child = info["children"]
            assert child["count"] == 1, child
            if mode < 2:
                assert not child["missing"] and child["nonzero"] == 1, child
                assert child["first_nonzero"] == 0x13572468, child
            else:
                # The child was terminated or abandoned before guest entry.
                assert child["missing"] == 1, child
                assert not child["jit_instructions"] and not child["interpreted"], child
            for report in ([info, child] if mode < 2 else [info]):
                assert bool(report["jit_instructions"]) == (engine == "jit"), report
                assert bool(report["interpreted"]) == (engine == "interp"), report
                assert not report["fallback"] and not report["exceptions"], report
            total = info["jit_instructions"] + child["jit_instructions"]
            print(f"{engine} launch={mode} {(time.monotonic()-start)*1000:.2f} ms, "
                  f"{total} translated, child reporting={not child['missing']}, zero fallback")
