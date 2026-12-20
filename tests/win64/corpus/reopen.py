"""Verify independent cursors and pinned identities through the guest file ABI."""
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
        external = Path(root) / "outside"
        external.mkdir()
        (folder / "foreign").symlink_to(external, target_is_directory=True)
        (folder / "pre1234.TMP").write_bytes(b"keep")
        original = folder / "sample"
        original.write_bytes(b"ABCDE")
        original_inode = original.stat().st_ino
        started = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.monotonic()-started)*1000
        if run.returncode:
            raise SystemExit(f"reopen {engine} line={run.returncode} {run.stderr[-200:]!r}")
        assert not run.stdout and not any(external.iterdir())
        renamed = folder / "renamed-Ω"
        assert renamed.stat().st_ino == original_inode and renamed.read_bytes() == b"A!CDE"
        assert (folder / "pre1234.TMP").read_bytes() == b"keep"
        assert {p.name for p in folder.iterdir()} == {"pre1234.TMP", "foreign", "renamed-Ω"}
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        print(f"reopen {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
