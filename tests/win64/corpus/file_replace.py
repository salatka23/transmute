"""Check object identity, guest metadata, and failure isolation independently on APFS."""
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
        foreign = Path(root) / "other"
        foreign.mkdir()
        (foreign / "other").write_bytes(b"untouched")
        (drive / "Incoming").mkdir(parents=True)
        (drive / "Backup").mkdir()
        (drive / "junction").symlink_to(foreign, target_is_directory=True)
        (drive / "bad-link").symlink_to(foreign / "other")
        original = drive / "original-Ω.bin"
        candidate = drive / "Incoming/new-雪.bin"
        backup = drive / "Backup/old.bin"
        for path, data in ((original, b"original"), (candidate, b"replacement"),
                           (backup, b"old-backup"), (drive / "single", b"one"), (drive / "next", b"two")):
            path.write_bytes(data)
        old_id = original.stat().st_ino
        candidate_id = candidate.stat().st_ino
        single_id = (drive / "next").stat().st_ino
        started = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.monotonic()-started)*1000
        if run.returncode:
            raise SystemExit(f"file_replace {engine} line={run.returncode} {run.stderr[-200:]!r}")
        assert not run.stdout
        assert original.stat().st_ino == candidate_id and original.read_bytes() == b"replacement"
        assert not candidate.exists()
        assert backup.stat().st_ino == old_id and backup.read_bytes() == b"original"
        assert int(original.stat().st_birthtime) == 1704067200
        assert int(original.stat().st_mtime) == 1735689612
        assert (drive / "single").stat().st_ino == single_id and (drive / "single").read_bytes() == b"two"
        assert not (drive / "next").exists()
        assert (foreign / "other").read_bytes() == b"untouched"
        assert (drive / "junction").is_symlink() and (drive / "bad-link").is_symlink()
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        print(f"file_replace {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
