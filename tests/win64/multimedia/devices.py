"""Run devices.c with made-up input. No device of the host is opened."""

from pathlib import Path
import subprocess
import sys
import tempfile

SCRIPT = "main keydown 0x42\nmain keyup 0x42\n"


def main():
    runner, fixture, scratch = sys.argv[1:]
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            script, prefix = Path(root, "events.txt"), Path(root, "prefix")
            script.write_text(SCRIPT)
            result = subprocess.run([runner, "--engine", engine, "--prefix", str(prefix), "--events", str(script),
                                     "--controllers", str(prefix / "pads.txt"), fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=100)
            assert not result.returncode, f"{engine}: devices.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
            assert result.stdout == b"had the devices to itself\n", result.stdout
            motors = (prefix / "pads.txt.motors").read_text().splitlines()
            assert motors == ["1 16384 65535", "1 0 0"], motors
        print(f"{engine}: raw input, exclusive mode and controllers work")


main()
