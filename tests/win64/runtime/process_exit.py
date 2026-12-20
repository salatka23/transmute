"""Verify Win32 process exit codes and DLL lifetime from every calling thread."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
# Each case records both the calling thread ID and a token in that thread's
# TLS. The DLL verifies both and the exact numbers of thread notifications.
for case in range(14):
    expected = 0x87654320 + case
    output = b"CRT atexit\n" if case == 4 else b""
    if case in (8, 9, 10, 12, 13):
        output += b"primary exited\n"
    if case == 12:
        output += b"descendant survived\n"
    if case != 5:
        output += b"process detach on caller\n"
    for engine in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            start = time.monotonic()
            run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats",
                                  "--arg", str(case), "--limit", "25000000", fixture],
                                 capture_output=True, timeout=9)
            assert run.returncode == expected & 255 and run.stdout == output, (case, engine, run)
            stats = json.loads(run.stderr)
            assert stats["exit_code"] == expected and not stats["exceptions"], stats
            workers = 0 if case == 11 else 2 if case == 12 else 1
            assert stats["workers"] == workers and stats["dll_attaches"] == 1, stats
            assert stats["dll_detaches"] == (case != 5), stats
            assert not stats["fallback"], stats
            assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
            assert bool(stats["interpreted"]) == (engine == "interp"), stats
            elapsed = time.monotonic() - start
            print(f"exit {case} {engine} returned {expected:#x} in {elapsed*1000:.2f} ms, "
                  f"{stats['jit_instructions']} translated, {stats['interpreted']} interpreted, no fallback")
