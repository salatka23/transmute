"""Drive input.c with an event script. No host input is read or sent."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile

SCRIPT = """main keydown 0x10
main keydown 0x41
main keyup 0x41
main keyup 0x10
main keydown 0x25
main keyup 0x25
main command 7
"""


def main():
    runner, fixture, scratch = sys.argv[1:]
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            script = Path(root, "events.txt")
            script.write_text(SCRIPT)
            result = subprocess.run([runner, "--engine", engine, "--prefix", str(Path(root, "prefix")), "--stats",
                                     "--events", str(script), fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
            assert not result.returncode, f"{engine}: input.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
            assert result.stdout == b"read the keyboard and the mouse\n", result.stdout
            stats = json.loads(result.stderr.decode().strip().splitlines()[-1])
            assert stats["exit_code"] == 0, stats
        print(f"{engine}: keyboard and mouse data match the script")


main()
