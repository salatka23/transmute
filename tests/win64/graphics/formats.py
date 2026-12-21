"""Independent raw storage and sampled color checks for dynamic D3D11 textures."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"mapped pixel texture",
    2: b"UpdateSubresource requires an unmapped default resource",
}
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        for case in (0, 3, *errors):
            start = time.perf_counter()
            run = subprocess.run(
                [runner, "--engine", mode, "--stats", "--prefix", home, "--arg", str(case), fixture],
                stdin=subprocess.DEVNULL, capture_output=True, timeout=30, env=env,
            )
            elapsed = time.perf_counter() - start
            stats = json.loads(run.stderr.splitlines()[0])
            assert not stats["fallback"] and not stats["windows"] and not stats["presents"], stats
            if mode == "jit":
                assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["interpreted"], stats
            else:
                assert stats["interpreted"] and not stats["jit_instructions"], stats
            assert stats["translated_shaders"] == 2, stats
            if case in errors:
                assert run.returncode == 125 and not run.stdout and errors[case] in run.stderr, run
                assert not any(stats[k] for k in ("metal_draws", "metal_commands", "readback_bytes")), stats
                continue
            name = b"typeless textures" if case == 3 else b"texture formats"
            assert run.returncode == 0 and run.stdout == b"D3D11 " + name + b" verified 16 encodings and 1245 texels\n", run
            assert stats["metal_draws"] == 35 and stats["metal_commands"] == 118, stats
            # Each 5x3 texture is copied back raw three times and decoded twice.
            # The final three draws check sRGB RGBA, sRGB BGRA, and RGBA16F.
            widths = (1, 2, 4, 4, 4, 4, 2, 4, 8, 4, 8, 16, 2, 4, 8, 4)
            expected = 15 * (3 * sum(widths) + 32 * 4 + 4 + 4 + 8)
            assert stats["readback_bytes"] == expected and not stats["live_objects"], stats
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["exit_code"], stats
            ops = stats["jit_instructions"] + stats["interpreted"]
            print(f"{mode} typeless={case == 3} draws=35 encodings=16 ops={ops} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
