"""Cross-check native and Win32 handles against an independently inspected prefix."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        base = Path(root)
        drive = base / "prefix"
        outside = base / "foreign"
        drive.mkdir()
        outside.mkdir()
        (outside / "sentinel").write_bytes(b"untouched")
        (drive / "junction").symlink_to(outside, target_is_directory=True)
        started = time.perf_counter()
        run = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.perf_counter()-started)*1000
        if run.returncode:
            raise SystemExit(f"nt_open {engine} line={run.returncode} {run.stderr[-200:]!r}")
        assert not run.stdout
        assert {file.name: file.read_bytes() for file in outside.iterdir()} == {"sentinel": b"untouched"}
        assert (drive / "junction").is_symlink()
        assert {file.name: file.read_bytes() for file in (drive / "renamed-Ω").iterdir()} == {
            "child-雪.bin": b"NT\x00file"}
        for path in ("native-Ω", "scratch", "bad", "outside"):
            assert not (drive / path).exists(), path
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        print(f"nt_open {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
