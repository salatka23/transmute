"""Drive the interactive Win64 example using guest messages only."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
with tempfile.TemporaryDirectory(dir=scratch) as root:
    home = str(Path(root).resolve())
    env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
    events = Path(root) / "events"
    events.write_text("focus text M1Ω\nmain command 101\nmain close\n", encoding="utf-8")
    for mode in ("jit", "interp"):
        start = time.perf_counter()
        result = subprocess.run(
            [runner, "--engine", mode, "--stats", "--prefix", Path(root)/mode,
             "--events", events, "--arg", "1", fixture],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=5, env=env,
        )
        elapsed = (time.perf_counter() - start) * 1000
        assert result.returncode == 0 and result.stdout == b"Win64 viewer closed\n", result
        stats = json.loads(result.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["pending_events"], stats
        assert stats["events"] == 5 and stats["windows"] == 3 and stats["paints"] >= 4, stats
        assert (stats["jit_instructions"] > 0) == (mode == "jit"), stats
        assert (stats["interpreted"] > 0) == (mode == "interp"), stats
        print(f"{mode} elapsed_ms={elapsed:.2f} paints={stats['paints']} callbacks={stats['callbacks']}")
