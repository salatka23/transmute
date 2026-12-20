"""Coherent disk, copy-on-write and parent/child guest code sections."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
expected = bytearray(0x12000)
expected[:5] = b"hello"
expected[65536+4093:65536+4101] = b"12345678"
for engine in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        drive = Path(root)
        shutil.copyfile(fixture, drive / "worker.exe")
        start = time.perf_counter()
        run = subprocess.run([runner, "--engine", engine, "--stats", "--prefix", drive, fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
        ms = 1000 * (time.perf_counter() - start)
        if run.returncode or run.stdout.replace(b"\r\n", b"\n") != b"disk=12345678 named=55667788 child=37 code=42,91,7 count=40000\n":
            raise SystemExit(f"{engine} exit={run.returncode}, stdout={run.stdout!r} stderr={run.stderr[-480:]!r}")
        stats = json.loads(run.stderr)
        if stats["exit_code"] or stats["fallback"] or stats["exceptions"]:
            raise SystemExit("unexpected status, fallback or exception")
        if engine == "jit" and (stats["interpreted"] or stats["invalidations"] < 2 or
                                stats["guest_jit_blocks"] < 3 or stats["guest_jit_instructions"] < 3 * 32 * 2):
            raise SystemExit("missing execution or invalidation of the three guest code versions")
        if engine == "interp" and (not stats["interpreted"] or stats["jit_instructions"]):
            raise SystemExit("missing interpreter execution")
        if (drive / "mapped.bin").read_bytes() != expected:
            raise SystemExit("incorrect disk bytes or file length")
        if list((drive / ".transmute").glob("section-[nu]-*")):
            raise SystemExit("pagefile backing outlived last view")
        print(f"sections {engine} {ms:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['guest_jit_instructions']} mapped ops, "
              f"{stats['guest_jit_blocks']} mapped blocks, {stats['invalidations']} invalidations, "
              f"{stats['fallback']} fallback")
