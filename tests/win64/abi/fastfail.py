"""Check the Win64 second-chance INT 29h contract in disposable processes."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time


def run(runner, image, scratch):
    # Main, worker while waiting, nested VEH, worker while spinning, dead stack.
    failure_site = None
    for mode, reason in enumerate((7, 5, 11, 5, 0xD5)):
        for engine in ("interp", "jit"):
            with tempfile.TemporaryDirectory(prefix="fastfail-", dir=scratch) as root:
                start = time.perf_counter()
                result = subprocess.run(
                    [runner, "--engine", engine, "--stats", "--prefix", root, "--arg", str(mode), image],
                    capture_output=True, timeout=10,
                )
                ms = (time.perf_counter() - start) * 1000
                assert result.returncode == 9 and result.stdout == b"", result
                lines = result.stderr.decode().splitlines()
                assert len(lines) == 2, lines
                match = re.fullmatch(
                    r"transmute-win64: noncontinuable fast-fail 0xc0000409 at guest RIP (0x[0-9a-f]+) "
                    r"\(RCX=(0x[0-9a-f]+)\)", lines[0],
                )
                assert match and int(match[2], 16) == reason, lines[0]
                stats = json.loads(lines[1])
                assert stats["exit_code"] == 0xC0000409 and stats["fallback"] == 0, stats
                assert stats["callbacks"] == int(mode == 2) and stats["exceptions"] == 1 + (mode == 2), stats
                assert stats["workers"] == int(mode in (1, 3)), stats
                pc = int(match[1], 16)
                if mode != 4:  # Both threads enter the same NOINLINE fail().
                    failure_site = failure_site or pc
                    assert pc == failure_site, lines[0]
                if mode not in (1, 3):
                    assert pc == stats["cpu"]["rip"] and stats["cpu"]["gpr"][1] == reason, stats
                if mode == 4:
                    assert stats["cpu"]["gpr"][4] == 1, stats
                assert (stats["jit_instructions"] > 0) == (engine == "jit"), stats
                assert (stats["interpreted"] > 0) == (engine == "interp"), stats
                print(f"fastfail mode={mode} engine={engine} reason={reason} "
                      f"jit={stats['jit_instructions']} fallback={stats['fallback']} ms={ms:.2f}")


if __name__ == "__main__":
    run(*(Path(p).resolve() for p in sys.argv[1:]))
