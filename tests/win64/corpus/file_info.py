"""Check an x64 handle query's volume-relative identity against its actual APFS file."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import unicodedata

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        then = time.perf_counter()
        run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.perf_counter()-then)*1000
        if run.returncode:
            raise SystemExit(f"file info {engine} exit={run.returncode} {run.stderr[-370:]!r}")
        folder = Path(root) / "Data"
        assert {unicodedata.normalize("NFC", p.name) for p in folder.iterdir()} == {"Ω.BIN", "b.txt"}
        target = folder / "Ω.BIN"
        info = target.stat()
        assert info.st_ino == struct.unpack("<Q", run.stdout)[0] and info.st_size == 5
        assert info.st_mtime_ns == 1704067200000010000, info.st_mtime_ns
        assert target.read_bytes() == b"ABCDE" and (folder / "b.txt").read_bytes() == b""
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        print(f"file_info {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
