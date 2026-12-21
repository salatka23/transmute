"""Run an owned GUI fixture in both engines with an optional event script.

Usage: surface.py RUNNER FIXTURE SCRATCH EXPECTED [EVENT-LINE]...
Checks the exact stdout, a zero exit code, a fully consumed script and that
no instruction fell back from the selected engine.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch = map(Path, sys.argv[1:4])
expected = sys.argv[4].encode() + b"\n"
script = "".join(line + "\n" for line in sys.argv[5:]).encode()
states = []
with tempfile.TemporaryDirectory(dir=scratch) as root:
    root = Path(root)
    home = root / "home"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home))
    for engine in ("jit", "interp"):
        cmd = [runner, "--engine", engine, "--stats", "--prefix", root / engine]
        if script:
            events = root / f"{engine}.events"
            events.write_bytes(script)
            cmd += ["--events", events]
        result = subprocess.run([*cmd, fixture], capture_output=True, timeout=40, env=env)
        assert result.returncode == 0 and result.stdout == expected, (cmd, result)
        reports = [json.loads(line) for line in result.stderr.splitlines() if line.startswith(b"{")]
        assert len(reports) == 1, result.stderr
        stats = reports[0]
        assert stats["exit_code"] == 0 and stats["pending_events"] == 0, stats
        assert not stats["fallback"], stats
        assert (stats["jit_instructions"] > 0) == (engine == "jit"), stats
        states.append(stats["cpu"]["gpr"][0])
    assert states[0] == states[1], states
print(expected.decode().strip())
