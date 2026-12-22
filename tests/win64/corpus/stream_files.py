"""Standard input and output attached to regular host files."""

from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch = (Path(p).resolve() for p in sys.argv[1:])
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(prefix="stream-files-", dir=scratch) as root:
        source, target = Path(root) / "in.txt", Path(root) / "out.txt"
        source.write_bytes(b"12345")
        with source.open("rb") as stdin, target.open("wb") as stdout:
            run = subprocess.run([runner, "--engine", mode, "--prefix", Path(root) / "prefix", fixture],
                                 stdin=stdin, stdout=stdout, stderr=subprocess.PIPE, timeout=20)
        if run.returncode or target.read_bytes() != b"hello!\n":
            raise SystemExit(f"{mode}: exit {run.returncode}, {target.read_bytes()!r}, {run.stderr!r}")
print("standard streams are files in both engines")
