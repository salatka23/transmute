"""Check actual PE execution against independent, modulo-32-bit arithmetic."""
import json
import pathlib
import subprocess
import sys

runner, image = sys.argv[1:]
assert pathlib.Path(image).is_file(), f"missing Windows fixture {image}"
for value, salt in [(0, 0), (1, 2), (7, 42), (0xFFFFFFFF, 0x70001011), (0x80000000, 0xffffffff)]:
    a = (value * 37 + salt) & 0xFFFFFFFF
    expected = (((a >> 7) ^ (a << 11) ^ 0x5a12b37d) + 3) & 0xFFFFFFFF
    states = []
    for engine in ("interp", "jit"):
        command = [runner, "--engine", engine, "--stats", "--arg", str(value), "--arg", str(salt), image]
        run = subprocess.run(command, capture_output=True, timeout=10)
        assert run.returncode == expected & 255, (command, run, expected)
        assert not run.stdout, run
        stats = json.loads(run.stderr)
        assert stats["exit_code"] == expected, stats
        assert stats["fallback"] == 0, stats
        assert stats["cpu"]["gpr"][0] == expected, stats
        if engine == "jit":
            assert stats["host"] == "arm64", stats
            assert stats["jit_blocks"] > 0 and stats["jit_instructions"] >= 4, stats
            assert stats["interpreted"] == 0, stats
        else:
            assert stats["jit_blocks"] == stats["jit_instructions"] == 0, stats
            assert stats["interpreted"] >= 4, stats
        states.append(stats["cpu"])
    assert states[0] == states[1], states
    print(f"input={value} salt={salt} exit={expected} jit={stats['jit_instructions']} fallback=0")

# A host diagnostic is distinct from a Windows program returning 125.
for engine in ("jit", "interp"):
    command = [runner, "--engine", engine, "--limit", "3", "--stats", image]
    run = subprocess.run(command, capture_output=True, timeout=10)
    assert run.returncode == 125 and not run.stdout, run
    counters, error = run.stderr.splitlines()
    s = json.loads(counters)
    assert s["exit_code"] is None and not s["fallback"], s
    assert s["jit_instructions"] + s["interpreted"] == 3, s
    assert (s["jit_instructions"] > 0) == (engine == "jit"), s
    assert f"at guest RIP {s['cpu']['rip']:#x}".encode() in error and b"instruction limit" in error, error
    assert s["cpu"]["x87"]["tags"] == 65535 and len(s["cpu"]["x87"]["registers"]) == 8
