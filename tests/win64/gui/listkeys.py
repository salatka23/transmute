"""Check virtual list text and keyboard activation through the idle guest queue."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


runner, fixture, scratch = map(Path, sys.argv[1:])
script = """class=SysListView32 expect-row 0 folder
class=SysListView32 expect-row 1 EMPTY
class=SysListView32 expect-row 2 Ω-雪.txt
class=SysListView32 expect-row 3 😀
class=SysListView32 keydown 40
class=SysListView32 keyup 40
class=SysListView32 keydown 16
class=SysListView32 keydown 35
class=SysListView32 keyup 35
class=SysListView32 keyup 16
class=SysListView32 keydown 17
class=SysListView32 keydown 36
class=SysListView32 keyup 36
class=SysListView32 keyup 17
class=SysListView32 keydown 40
class=SysListView32 keyup 40
class=SysListView32 keydown 17
class=SysListView32 keydown 16
class=SysListView32 keydown 18
class=SysListView32 keydown 13
class=SysListView32 keyup 13
class=SysListView32 keyup 18
class=SysListView32 keyup 16
class=SysListView32 keyup 17
class=SysListView32 expect-row 0 opened-π
main close
""".replace(" EMPTY", " ")
states = []
with tempfile.TemporaryDirectory(dir=scratch) as root:
    root = Path(root)
    home, events = root / "home", root / "commands"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), TMPDIR=str(home))

    def run(engine, data):
        events.write_text(data, encoding="utf-8")
        cmd = [runner, "--engine", engine, "--prefix", root / engine, "--stats",
               "--events", events, fixture]
        return subprocess.run(cmd, capture_output=True, timeout=10, env=env)

    for engine in ("jit", "interp"):
        result = run(engine, script)
        assert result.returncode == 0 and result.stdout == b"GUI list keyboard OK\n", result
        stats = json.loads(result.stderr)
        assert stats["exit_code"] == 0 and stats["windows"] == 3, stats
        assert stats["events"] == 26 and stats["pending_events"] == 0, stats
        assert stats["fallback"] == stats["exceptions"] == 0, stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        states.append(stats["cpu"])
        print(engine, {k: stats[k] for k in ("jit_instructions", "interpreted", "messages", "callbacks")})
        for row, diagnostic in (("100000000 missing", b"list row missing"),
                                ("0 wrong", b"list row text mismatch")):
            result = run(engine, f"class=SysListView32 expect-row {row}\nmain close\n")
            assert result.returncode == 125 and diagnostic in result.stderr, result
            assert b"folder" not in result.stderr
    assert states[0] == states[1]
    for invalid in ("main expect-row 0 label", "class=Edit expect-row 0 label",
                    "class=SysListView32 expect-row 2", "class=SysListView32 expect-row -1 label",
                    "class=SysListView32 expect-row 0 " + "x" * 32768):
        result = run("jit", invalid)
        assert result.returncode == 125 and b"event script" in result.stderr, result
