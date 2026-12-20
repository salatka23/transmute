"""Metal indirect commands and D3D11 buffer/texture transfer semantics."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
errors = {
    1: b"buffer lacks DRAWINDIRECT_ARGS",
    2: b"invalid indirect argument range",
    3: b"invalid indirect argument range",
    4: b"mapped copy subresource",
    5: b"invalid copy destination region",
    6: b"invalid copy source region",
    7: b"invalid copy subresource index",
    8: b"indexed vertex out of range",
    9: b"instance fetch outside Metal buffer",
    10: b"index fetch outside Metal buffer",
    11: b"identical copy subresource",
    12: b"invalid copy destination region",
}
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        home = str(Path(root).resolve())
        env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
        for case in (0, 13, *errors):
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
                counters = ("metal_draws", "metal_commands", "metal_indirect_draws", "readback_bytes")
                assert not any(stats[k] for k in counters), stats
                continue
            assert run.returncode == 0 and run.stdout == b"D3D11 indirect verified 3072 pixels and 80 argument bytes\n", run
            assert stats["metal_draws"] == stats["metal_indirect_draws"] == 2, stats
            # 3 aligned buffer copies, 1 clear, 2 draws and 3 texture copies.
            # The five-byte region uses shared storage. Empty copies and
            # zero-count draws also submit no Metal commands.
            assert stats["metal_commands"] == 9, stats
            assert stats["readback_bytes"] == 3072 * 4 + 2 * 80 and not stats["live_objects"], stats
            assert stats["metal_ns"] > 0 and not stats["exceptions"] and not stats["exit_code"], stats
            ops = stats["jit_instructions"] + stats["interpreted"]
            print(f"{mode} step={2 if case else 1} indirect_draws=2 pixels=3072 ops={ops} wall_ms={1000 * elapsed:.2f} "
                  f"metal_ns={stats['metal_ns']} completed_commands_per_second={9e9 / stats['metal_ns']:.1f}")
