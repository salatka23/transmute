"""SDL 2's Direct3D 9 renderer, from the unmodified release DLL, on both engines.

scripts/win64/fetch-sdl2.sh downloads SDL2.dll; without it the test skips.
"""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch, sdl = map(Path, sys.argv[1:])
if not sdl.exists():
    print("SDL2.dll not fetched (scripts/win64/fetch-sdl2.sh)")
    sys.exit(77)
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        app = Path(root) / "app"
        app.mkdir()
        shutil.copy(fixture, app / fixture.name)
        shutil.copy(sdl, app / "SDL2.dll")
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", mode, "--stats", "--prefix", Path(root) / "prefix", app / fixture.name],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=60,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0 and run.stdout == b"SDL2 direct3d renderer verified 3072 pixels\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["metal_draws"] >= 3 and stats["presents"] == 1, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} wall_ms={1000 * elapsed:.2f} draws={stats['metal_draws']} "
              f"shaders={stats['translated_shaders']} metal_ns={stats['metal_ns']}")
