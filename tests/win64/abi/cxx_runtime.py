"""C++ termination handlers, thread-local state and exception message ownership."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch = map(Path, sys.argv[1:])
# A user terminate handler may exit explicitly. If it returns, abort runs.
answers = [
    (0, b"C++ CRT copy and handlers OK\n"),
    (3, b"terminate\nSIGABRT\n"),
    (3, b"terminate\nSIGABRT\n"),
    (3, b"terminate\nSIGABRT\n"),
    (3, b"terminate\nSIGABRT\n"),
    (3, b"pure virtual\nSIGABRT\n"),
    (0x76543211, b"user handler\n"),
    (3, b"terminate\nSIGABRT\n"),
    (3, b"recursive\nSIGABRT\n"),
]
for case, (code, output) in enumerate(answers):
    cpus = []
    for mode in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            run = subprocess.run([runner, "--engine", mode, "--prefix", root, "--stats", "--arg", str(case),
                                  "--limit", "50000", fixture], timeout=10, capture_output=True)
            assert run.returncode == code & 255 and run.stdout == output, (mode, case, run)
            stats = json.loads(run.stderr)
            assert stats["exit_code"] == code and stats["exceptions"] == (case in (3, 7)), stats
            assert stats["workers"] == (case in (0, 5)), stats
            assert not stats["fallback"], stats
            assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
            assert bool(stats["interpreted"]) == (mode == "interp"), stats
            cpus.append(stats["cpu"])
            print(f"C++ CRT case {case} {mode} returned {code}, {stats['callbacks']} callbacks, "
                  f"{stats['jit_instructions']} translated, {stats['interpreted']} interpreted, no fallback")
    if case != 5:  # Worker may interrupt the main thread at any instruction.
        assert cpus[0] == cpus[1], cpus
