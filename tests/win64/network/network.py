"""Winsock, resolver and IP Helper behaviour in private and host network modes.

Host mode binds 127.0.0.1 and ::1 only and never resolves external names.
"""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

TAG = 0x4E455457
PHASES = (
    ("resolve", b"resolve ok\n", ("private", "host")),
    ("stream", b"stream ok 65536\n", ("private", "host")),
    ("events", b"events ok\n", ("private", "host")),
    ("datagrams", b"datagrams ok\n", ("private", "host")),
    ("interfaces", b"interfaces ok\n", ("private", "host")),
    ("overlapped", b"overlapped ok\n", ("host",)),
    ("ipv6", b"ipv6 ok\n", ("host",)),
)


def inspect(runner, fixture):
    proc = subprocess.run([runner, "--inspect-imports", fixture], stdin=subprocess.DEVNULL,
                          capture_output=True, check=True, timeout=5)
    info = json.loads(proc.stdout)
    missing = [imp for imp in info["imports"] if imp["binding"] != "service"]
    if info["machine"] != "amd64" or missing:
        raise SystemExit(f"Unexpected fixture imports {missing}")


def main():
    if len(sys.argv) != 4:
        raise SystemExit("network.py RUNNER EXE SCRATCH")
    runner, fixture, scratch = (Path(arg).resolve() for arg in sys.argv[1:])
    inspect(runner, fixture)
    for mode in ("private", "host"):
        start = time.monotonic()
        count = 0
        for phase, (name, expected, modes) in enumerate(PHASES):
            if mode not in modes:
                continue
            with tempfile.TemporaryDirectory(dir=scratch) as root:
                command = [runner, "--engine", "jit", "--prefix", root, "--stats", "--network", mode,
                           "--arg", str(TAG), "--arg", str(phase), fixture]
                proc = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
            label = f"network {mode} {name}"
            try:
                stats = json.loads(proc.stderr)
            except (ValueError, UnicodeError):
                raise SystemExit(f"{label} exit={proc.returncode} stderr={proc.stderr[-600:]!r}") from None
            if proc.returncode or stats["exit_code"] or stats["exceptions"] or stats["fallback"]:
                raise SystemExit(f"{label} failed at guest line {stats['exit_code']}, "
                                 f"exceptions={stats['exceptions']}, fallback={stats['fallback']}")
            if proc.stdout != expected:
                raise SystemExit(f"{label} printed {proc.stdout!r}, expected {expected!r}")
            count += 1
        print(f"network {mode}: {count} phases, no fallback, {(time.monotonic() - start) * 1000:.0f} ms")


if __name__ == "__main__":
    main()
