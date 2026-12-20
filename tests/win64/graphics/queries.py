"""D3D11 query objects, visibility results, predication and public capabilities."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"event query cannot begin",
    2: b"active predicate cannot be bound",
    3: b"bound predicate cannot be issued",
    4: b"expected an occlusion predicate",
}
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        for case in (0, *errors):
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
            assert stats["translated_shaders"] == (0 if case else 2), stats
            if case in errors:
                assert run.returncode == 125 and not run.stdout and errors[case] in run.stderr, run
                assert not any(stats[k] for k in ("metal_draws", "metal_commands", "readback_bytes")), stats
                continue
            expected = b"D3D11 queries verified 512,128,0,256,384 samples and 768 pixels\n"
            assert run.returncode == 0 and run.stdout == expected, run
            # 2 clears, 7 actual draws and 2 copies. Predicated draws,
            # clears and copies must stay off the queue.
            assert stats["metal_draws"] == 7 and stats["metal_commands"] == 11, stats
            assert stats["readback_bytes"] == 768 * 4 and not stats["live_objects"], stats
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["exit_code"], stats
            ops = stats["jit_instructions"] + stats["interpreted"]
            print(f"{mode} draws=7 visible_samples=1152 ops={ops} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} completed_commands_per_second={11e9 / stats['metal_ns']:.1f}")
