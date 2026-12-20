"""Drive an offscreen PE through its own message queue without desktop input."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
script = "# UTF-8\nclass=eDiT text A\r\nfocus text Ω\nmain command 0x501\nmain close\n".encode()
states = []
with tempfile.TemporaryDirectory(dir=scratch) as root:
    root = Path(root)
    home, events = root / "home", root / "commands"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home))

    def run(engine, data):
        events.write_bytes(data)
        cmd = [runner, "--engine", engine, "--prefix", root / engine, "--stats",
               "--events", events, fixture]
        return subprocess.run(cmd, capture_output=True, timeout=10, env=env)

    for engine in ("jit", "interp"):
        start = time.perf_counter()
        result = run(engine, script)
        elapsed = (time.perf_counter() - start) * 1000
        assert result.returncode == 0 and result.stdout == b"GUI scripted edit and save OK\n", result
        stats = json.loads(result.stderr)
        assert stats["exit_code"] == 0 and stats["windows"] == 3, stats
        assert stats["events"] == 4 and stats["pending_events"] == 0, stats
        assert (root / engine / "scripted.txt").read_bytes() == bytes.fromhex("4100a903")
        assert (stats["jit_instructions"] > 0) == (engine == "jit") and not stats["fallback"], stats
        assert (stats["interpreted"] > 0) == (engine == "interp"), stats
        states.append(stats["cpu"])
        print(f"{engine} {elapsed:.2f} ms, {stats['messages']} messages, "
              f"{stats['jit_instructions']} JIT instructions, 0 fallback")
    assert states[0] == states[1], states
    for bad in (b"other text try", b"focus text \xff", b"main command 65536", b"main keyup 256",
                b"main command -1", b"main close 1", b"class= close", b"main send 1234",
                b"focus text \x00", b"main text " + b"a"*65537):
        result = run("jit", bad)
        assert result.returncode == 125 and b"event script" in result.stderr, result
        assert not result.stdout and b'"jit_instructions"' not in result.stderr, result
    result = run("jit", script + b"main close\n")
    assert result.returncode == 125 and b"unconsumed" in result.stderr, result
    stats = json.loads(result.stderr.splitlines()[0])
    assert stats["exit_code"] is None and stats["pending_events"] == 1, stats
