"""Known Win64 Shell metadata and image-list behavior on an owned guest drive."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
# Derive two never-executed samples from our own PE. SHGFI_EXETYPE encodes
# the requested subsystem version only for a graphical Windows application.
image = bytearray(fixture.read_bytes())
header = struct.unpack_from("<I", image, 0x3c)[0]
assert image[header:header+4] == b"PE\0\0"
optional = header + 24
struct.pack_into("<HH", image, optional+48, 10, 3)
states = []
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        work = Path(root).resolve()
        home, prefix = work / "home", work / "drive"
        home.mkdir()
        env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), TMPDIR=str(home))
        docs = prefix / "Docs Ω"
        (docs / "subdirectory").mkdir(parents=True)
        (work / "outside").write_bytes(b"untouched")
        (prefix / "escape").symlink_to(work / "outside")
        (docs / "🌱.txt").write_bytes(b"plain")
        for subsystem, name in ((2, "app.exe"), (3, "console.exe")):
            struct.pack_into("<H", image, optional+68, subsystem)
            (prefix / name).write_bytes(image)
        cmd = [runner, "--engine", engine, "--prefix", prefix, "--stats", fixture]
        start = time.perf_counter()
        result = subprocess.run(cmd, capture_output=True, timeout=15, env=env)
        ms = (time.perf_counter() - start) * 1000
        assert result.returncode == 0 and result.stdout == b"GUI shell icons and file types OK\n", result
        stats = json.loads(result.stderr)
        assert not stats["fallback"] and not stats["exceptions"], stats
        assert stats["workers"] == 1 and not stats["appkit_events"], stats
        assert (stats["jit_instructions"] > 0) == (engine == "jit"), stats
        assert (stats["interpreted"] > 0) == (engine == "interp"), stats
        assert (work / "outside").read_bytes() == b"untouched"
        assert not (prefix / "unmapped.xyz").exists()
        states.append(stats["cpu"])
        print(f"{engine} {stats['services']} services, {stats['jit_instructions']} JIT / "
              f"{stats['interpreted']} interpreted, {ms:.2f} ms")
assert states[0] == states[1], states
