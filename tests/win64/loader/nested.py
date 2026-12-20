"""Verify Windows module identities for DLLs from different search directories."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

runner, fixture, sibling, other, scratch = map(Path, sys.argv[1:])
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        drive = Path(root)
        app = drive / "Program Files/資料"
        app.mkdir(parents=True)
        (drive / "other").mkdir()
        shutil.copyfile(fixture, app / "nested.exe")
        shutil.copyfile(sibling, app / "late64.dll")
        shutil.copyfile(other, drive / "other/remote.dll")
        result = subprocess.run([runner, "--engine", mode, "--stats", "--prefix", drive,
                                 "--cwd", r"C:\other", app / "nested.exe", "/S"],
                                capture_output=True, timeout=15)
        assert result.returncode == 0 and result.stdout == b"nested image and DLL paths OK\n", result
        stats = json.loads(result.stderr)
        assert stats["exit_code"] == stats["exceptions"] == stats["fallback"] == 0, stats
        assert stats["dll_attaches"] == stats["dll_detaches"] == 2, stats
        assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
        assert bool(stats["interpreted"]) == (mode == "interp"), stats
