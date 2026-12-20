"""Verify three levels of active catches against native C++ and exact lifetime traces."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, native, image, scratch = map(Path, sys.argv[1:])
# Function return, ordered destructors/visited scopes, number of throws.
cases = [(1, "aIxbMyB2zA1O", 2), (11, "aIxbMyB2zAOl1", 3),
         (12, "aIxbMyBA1Om2", 3), (13, "aIxbMycB2A1On3", 3),
         (1, "aIxMqBzA1O", 2), (1, "aIxbMycDwC3vB2zA1O", 3),
         (22, "aIxbMyB2A1O", 2), (13, "aIxMqcBA1On3", 3)]
baseline = subprocess.check_output([native], timeout=10).decode().splitlines()
assert baseline == [f"{i} {code} {trace}" for i, (code, trace, _) in enumerate(cases)], baseline
for i, (code, trace, throws) in enumerate(cases):
    cpus = []
    for mode in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            before = time.monotonic()
            run = subprocess.run([runner, "--engine", mode, "--prefix", root, "--stats", "--arg", str(i),
                                  "--limit", "50000", image], timeout=10, capture_output=True)
            ms = (time.monotonic()-before)*1000
            assert run.returncode == code and run.stdout == (trace+"\n").encode(), (mode, i, run)
            stats = json.loads(run.stderr)
            assert stats["exit_code"] == code and stats["exceptions"] == throws, stats
            assert not stats["fallback"] and stats["callbacks"] >= 10, stats
            assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
            assert bool(stats["interpreted"]) == (mode == "interp"), stats
            cpus.append(stats["cpu"])
            print(f"{mode} C++ scope {i} {ms:.2f} ms, {trace}, {stats['callbacks']} callbacks, "
                  f"{stats['jit_instructions']} translated, {stats['interpreted']} interpreted")
    assert cpus[0] == cpus[1], cpus
