"""A virtual non-sparse volume reports logical sizes, including DWORD sentinels."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        drive = Path(root) / "drive"
        folder = drive / "Temp"
        folder.mkdir(parents=True)
        (folder / "case-Ω.bin").write_bytes(b"1234567")
        external = Path(root) / "outside"
        external.write_bytes(b"unrelated")
        (folder / "link").symlink_to(external)
        # Sparse host fixtures avoid allocating a multi-gigabyte data file.
        for path, logical in (("large", (1 << 32) + 37), ("sentinel", (1 << 32) - 1)):
            with (folder / path).open("wb") as file:
                file.truncate(logical)
            meta = (folder / path).stat()
            assert meta.st_size == logical and meta.st_blocks * 512 < 1048576
        started = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.monotonic()-started)*1000
        if run.returncode:
            raise SystemExit(f"volume {engine} line={run.returncode} {run.stderr[-200:]!r}")
        assert not run.stdout and external.read_bytes() == b"unrelated"
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        print(f"volume {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
