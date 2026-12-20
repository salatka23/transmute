"""Verify explicit prefix reboot against a host-side byte manifest."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])


def replay(prefix, applied=0, missing=0, failed=0, first_error=0):
    run = subprocess.run([runner, "--prefix", prefix, "--prefix-reboot"], stdin=subprocess.DEVNULL,
                         capture_output=True, timeout=10)
    if run.returncode != int(bool(failed)):
        raise SystemExit(f"prefix reboot exited {run.returncode}: {run.stdout!r} {run.stderr[-200:]!r}")
    expected = dict(applied=applied, missing=missing, failed=failed, first_error=first_error)
    if json.loads(run.stdout) != expected:
        raise SystemExit(f"incorrect queue outcome {run.stdout!r}, expected {expected}")


for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        start = time.perf_counter()
        prefix = Path(root) / "drive"
        (prefix / "helper").mkdir(parents=True)
        other = Path(root) / "other"
        other.mkdir()
        known = {"pending.bin": b"renamed\x00\xff", "replace.dat": b"new", "present.dat": b"old",
                 "helper/Uninst.exe": b"owned helper"}
        for path, data in known.items():
            (prefix / path).write_bytes(data)
        instructions = 0

        def guest(phase):
            global instructions
            run = subprocess.run([runner, "--engine", mode, "--prefix", prefix, "--stats", "--arg", str(phase),
                                  fixture], stdin=subprocess.DEVNULL, capture_output=True, timeout=10)
            if run.returncode or run.stdout:
                raise SystemExit(f"{mode} phase {phase} exit={run.returncode}, {run.stdout!r} {run.stderr[-200:]!r}")
            stats = json.loads(run.stderr)
            ops = stats["jit_instructions" if mode == "jit" else "interpreted"]
            if not ops or stats["fallback"] or stats["exceptions"] or stats["exit_code"]:
                raise SystemExit(f"{mode} execution counter mismatch")
            instructions += ops

        guest(0)
        for arguments in (["--prefix-reboot"], ["--prefix", "", "--prefix-reboot"],
                          ["--prefix", prefix, "--prefix-reboot", fixture]):
            invalid = subprocess.run([runner, *arguments], stdin=subprocess.DEVNULL,
                                     capture_output=True, timeout=10)
            if invalid.returncode != 125 or invalid.stdout or b"--prefix-reboot" not in invalid.stderr:
                raise SystemExit(f"unsafe replay command accepted {arguments!r}")
        replay(other)
        guest(1)
        if any((prefix / path).read_bytes() != data for path, data in known.items()):
            raise SystemExit("deferred operation ran before requested reboot")
        replay(prefix, applied=4, missing=1)
        guest(2)
        replay(prefix)
        if (prefix / "helper").exists() or (prefix / "replace.dat").exists():
            raise SystemExit("file or empty directory removal failed")
        if (prefix / "重命名 Ω.bin").read_bytes() != known["pending.bin"] or \
                (prefix / "present.dat").read_bytes() != b"new":
            raise SystemExit("rename or replacement disk bytes differ")
        (prefix / "nonempty").mkdir()
        blocked = prefix / "nonempty" / "owned"
        blocked.write_bytes(b"preserve")
        (prefix / "source").write_bytes(b"retry")
        (prefix / "collision").write_bytes(b"untouched")
        guest(3)
        for _ in range(2):
            replay(prefix, failed=2, first_error=145)
            if blocked.read_bytes() != b"preserve" or (prefix / "collision").read_bytes() != b"untouched":
                raise SystemExit("failed operation changed original files")
        blocked.unlink()
        (prefix / "collision").unlink()
        replay(prefix, applied=2)
        replay(prefix)
        if (prefix / "nonempty").exists() or (prefix / "collision").read_bytes() != b"retry":
            raise SystemExit("failed retry")
        elapsed = (time.perf_counter() - start) * 1000
        print(f"deferred moves {mode} {elapsed:.2f} ms, {instructions} guest instructions, "
              "4 guest launches, 7 explicit replays, 0 fallback")
