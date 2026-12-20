"""Verify a guest IPersistStream binary CLSID + payload round trip."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import uuid
import struct

expected = uuid.UUID("630b3211-f986-4432-a165-aac01e6502e8").bytes_le + struct.pack("<II", 0x31445354, 0xFEDA0246)

runner, fixture, scratch = map(Path, sys.argv[1:])
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        before = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.monotonic()-before)*1000
        if run.returncode:
            raise SystemExit(f"persist {engine} line={run.returncode} {run.stderr[-240:]!r}")
        assert run.stdout == expected, run.stdout
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        assert stats["callbacks"] >= 20 and stats["services"] >= 30, stats
        print(f"persist {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['callbacks']} callbacks, {stats['jit_instructions']} JIT ops, "
              f"{stats['interpreted']} interpreted, no fallback")
