"""Click a notification icon, use its menu and close a window by its title."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch = map(Path, sys.argv[1:])
script = 'tray click\ntray menu\nclass=#32768 command 42\ntitle="Main window" close\n'
with tempfile.TemporaryDirectory(dir=scratch) as root:
    root = Path(root)
    home, events = root / "home", root / "commands"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home))

    def run(engine, data):
        events.write_text(data, encoding="utf-8")
        cmd = [runner, "--engine", engine, "--prefix", root / engine, "--stats", "--events", events, fixture]
        return subprocess.run(cmd, capture_output=True, timeout=30, env=env)

    for engine in ("jit", "interp"):
        result = run(engine, script)
        assert result.returncode == 0 and result.stdout == b"GUI notification icons OK\n", result
        stats = json.loads(result.stderr)
        assert stats["pending_events"] == 0 and not stats["fallback"], stats
    for bad in ("tray close", "main click", "tray menu 1", 'title="" close', 'title="A close', 'title="A"close'):
        result = run("jit", bad)
        assert result.returncode == 125 and b"event script" in result.stderr, result
print("GUI notification icons OK")
