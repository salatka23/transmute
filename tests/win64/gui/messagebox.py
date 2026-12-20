"""Modal dialogs answer only explicit guest input, never real desktop prompts."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
choices = "".join(f"class=#32770 command {button}\n" for button in (7,2,11,5))
for engine in ("jit","interp"):
    for script, expected, windows in (
        ("", b"GUI dialog requires selection OK\n", 1),
        (choices, b"GUI dialog choices OK\n", 19),
        ("main command 7\n", None, 1),
    ):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            home = Path(root) / "home"
            home.mkdir()
            env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home))
            cmd = [runner,"--engine",engine,"--prefix",root,"--stats"]
            if script:
                events = Path(root) / "events"
                events.write_text(script)
                cmd += ["--events",events]
            start = time.perf_counter()
            result = subprocess.run([*cmd,fixture], capture_output=True, timeout=15, env=env)
            ms = (time.perf_counter()-start)*1000
            stats = json.loads(result.stderr.splitlines()[0])
            assert stats["windows"] == windows and stats["events"] == script.count("\n"), stats
            if expected is None:
                assert result.returncode == 125 and b"unconsumed" in result.stderr, result
                assert stats["pending_events"] == 1 and stats["exit_code"] is None, stats
            else:
                assert result.returncode == 0 and result.stdout == expected, result
                assert not stats["pending_events"] and stats["exit_code"] == 0, stats
            assert not stats["fallback"] and (stats["jit_instructions"] > 0) == (engine == "jit"), stats
            assert (stats["interpreted"] > 0) == (engine == "interp"), stats
            print(f"{engine} {windows} windows, {stats['events']} events, {ms:.2f} ms")
