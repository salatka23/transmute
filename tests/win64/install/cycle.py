"""A self-contained x64 installer must deploy an executable that actually runs."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, setup, payload, wow, scratch = map(Path, sys.argv[1:])
sha256 = hashlib.sha256(payload.read_bytes()).digest()
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch, prefix="install-") as root:
        outer = Path(root)
        prefix, home = outer / "drive", outer / "home"
        home.mkdir()
        target = prefix / "Editor Δ"
        binary = target / "edit.exe"
        document = prefix / "editor-π.txt"
        env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home))
        start = time.perf_counter()

        def run(action, expected, code=0):
            p = subprocess.run([runner, "--engine", mode, "--stats", "--prefix", prefix,
                                setup, action], capture_output=True, timeout=30, env=env)
            assert p.returncode == code and p.stdout == expected, p
            stats = json.loads(p.stderr)
            assert stats["exit_code"] == code and not stats["fallback"], stats
            assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
            return stats["services"]

        process = subprocess.run([runner, "--prefix", prefix, wow], env=env,
                                 capture_output=True, timeout=15)
        assert process.returncode == 125 and b"WoW64" in process.stderr, process
        assert not target.exists()
        count = run("/launch", b"absent\n", 2)
        count += run("/install", b"installed\n")
        assert hashlib.sha256(binary.read_bytes()).digest() == sha256
        count += run("/install", b"already installed\n", 80)
        for i in range(2):
            count += run("/launch", b"GUI Unicode edit, save and reopen OK\nlaunched\n")
            assert document.read_bytes() == "Hi Ω🚀\r\nFX".encode("utf-16le")
        count += run("/uninstall", b"uninstalled\n")
        assert not target.exists() and document.is_file()
        count += run("/launch", b"absent\n", 2)
        # An installer collision must never overwrite an unrelated file.
        target.mkdir()
        binary.write_bytes(b"existing")
        count += run("/install", b"already installed\n", 80)
        assert binary.read_bytes() == b"existing"
        count += run("/uninstall", b"absent\n", 2)
        assert binary.read_bytes() == b"existing"
        print(f"{mode} self-contained install, two launches, uninstall, conflict and WoW64 "
              f"checks passed in {time.perf_counter()-start:.3f}s, parent services={count}")
