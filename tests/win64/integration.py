"""Run owned PE programs with isolated prefixes and compare observable state."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


EXPECTED = {
    "modules": b"DLL 108/73; callbacks 2; Win64 OK\n",
}


def run(runner, image, scratch):
    states = []
    expected = EXPECTED[image.stem]
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(prefix="prefix-", dir=scratch) as root:
            cmd = [runner, "--engine", engine, "--stats", "--prefix", root, image]
            result = subprocess.run(cmd, capture_output=True, timeout=25)
            assert result.returncode == 0, (cmd, result)
            assert result.stdout == expected, (cmd, result)
            s = json.loads(result.stderr)
            assert s["exit_code"] == 0 and s["services"] > 0, s
            if image.stem == "modules":
                assert s["callbacks"] >= 2 and s["dll_attaches"] == s["dll_detaches"] == 2 and s["relocations"] >= 1, s
            if engine == "jit":
                assert s["jit_blocks"] > 0 and s["jit_instructions"] > 0, s
                assert s["fallback"] == s["interpreted"] == 0, s
            else:
                assert s["jit_blocks"] == s["jit_instructions"] == 0 and s["interpreted"] > 0, s
            print(f"{image.name} {engine} exit=0 services={s['services']} callbacks={s['callbacks']} "
                  f"jit={s['jit_instructions']} fallback={s['fallback']}")
            states.append(s["cpu"])
    assert states[0] == states[1], states


if __name__ == "__main__":
    run(*map(Path,sys.argv[1:]))
