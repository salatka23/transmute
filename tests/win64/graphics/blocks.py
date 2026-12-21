"""Check packed block bytes, mip tails and offscreen Metal decoding."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"misaligned compressed texture update",
    2: b"short UpdateSubresource source pitch",
    3: b"misaligned compressed texture copy",
    4: b"misaligned compressed texture copy",
    5: b"misaligned compressed texture update",
    6: b"misaligned compressed texture copy",
}
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        for case in (0, 8, 7, *errors):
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
            assert run.returncode == 0, run
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["live_objects"], stats
            if case == 7:
                assert run.stdout == b"BC3 wide ramp verified 256 samples and 176 source bytes\n", run
                assert stats["metal_draws"] == 4 and stats["metal_commands"] == 10, stats
                assert stats["readback_bytes"] == 176 + 256 * 4, stats
                continue
            name = b"typeless blocks" if case == 8 else b"block compression"
            assert run.stdout == b"DXBC " + name + b" verified 3072 pixels and 1760 source bytes\n", run
            assert stats["metal_draws"] == 48 and stats["metal_commands"] == 120, stats
            # 8x8, 4x4, 2x2 and 1x1 occupy 4+1+1+1 blocks. Also read
            # a second 8x8 image after copying a single block. Four
            # encodings use 8-byte blocks, eight use 16-byte blocks.
            packed = (4 + 1 + 1 + 1 + 4) * (4 * 8 + 8 * 16)
            assert stats["readback_bytes"] == packed + 3072 * 4, stats
            ops = stats["jit_instructions"] + stats["interpreted"]
            print(f"{mode} typeless={case == 8} draws=48 ops={ops} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} readback_bytes={stats['readback_bytes']}")
