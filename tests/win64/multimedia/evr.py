"""Run evr.c and compare the pictures that its presenter got with what went in."""

from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from samples import FRAMES, SIZE, avi, film, tone, turned

SIDE, PICTURES = 32, 6


def colors(picture):
    """Without the byte that no one uses."""
    return bytes(b for i, b in enumerate(picture) if i % 4 != 3)


def generated(n):
    first = 0xff000000 | (n * 40) << 16 | (255 - n * 30) << 8 | n * 17
    return struct.pack(f"<{SIDE}I", *(first ^ i for i in range(SIDE))) * SIDE


def main():
    runner, fixture, scratch = sys.argv[1:]
    pictures = film()
    movie = avi(pictures, tone())
    pictures = turned(pictures)  # the presenter reads the top row first
    expected = {0: [(n * 400000, pictures[n * SIZE:(n + 1) * SIZE]) for n in range(FRAMES)],
                1: [(n * 400000, generated(n)) for n in range(PICTURES)], 2: []}
    for engine in ("interp", "jit"):
        for mode, wanted in expected.items():
            with tempfile.TemporaryDirectory(dir=scratch) as folder:
                root = Path(folder)
                (root / "film.avi").write_bytes(movie)
                result = subprocess.run([runner, "--engine", engine, "--prefix", folder, "--arg", str(mode), fixture],
                                        stdin=subprocess.DEVNULL, capture_output=True, timeout=50)
                assert not result.returncode, f"{engine}, mode {mode}: evr.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
                seen, at = (root / "seen").read_bytes() if wanted else b"", 0
                for n, (time, picture) in enumerate(wanted):
                    assert abs(struct.unpack_from("<q", seen, at)[0] - time) <= 10, (mode, n)
                    assert colors(seen[at + 8:at + 8 + len(picture)]) == colors(picture), f"{engine}, mode {mode}: picture {n}"
                    at += 8 + len(picture)
                assert at == len(seen)
        print(f"{engine}: the presenter and the mixer of the program got every picture")


main()
