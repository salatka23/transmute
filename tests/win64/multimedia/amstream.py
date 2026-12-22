"""Run amstream.c and compare the pictures and the sound with what the film holds."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from samples import FRAMES, SIZE, avi, film, tone, turned


def colors(picture):
    """Without the byte that no one uses."""
    return bytes(b for i, b in enumerate(picture) if i % 4 != 3)


def main():
    runner, fixture, scratch = sys.argv[1:]
    pictures, sound = film(), tone()
    movie = avi(pictures, sound)
    pictures = turned(pictures)  # surfaces begin with the top row
    for engine in ("interp", "jit"):
        for mode, name in enumerate(("player", "reader")):
            with tempfile.TemporaryDirectory(dir=scratch) as folder:
                root = Path(folder)
                (root / "film.avi").write_bytes(movie)
                result = subprocess.run([runner, "--engine", engine, "--prefix", folder, "--stats", "--arg", str(mode), fixture],
                                        stdin=subprocess.DEVNULL, capture_output=True, timeout=50)
                assert not result.returncode, f"{engine}, {name}: amstream.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
                seen = (root / "seen").read_bytes()
                assert len(seen) == FRAMES * (8 + SIZE), (engine, name, len(seen) / (8 + SIZE))
                for n in range(FRAMES):
                    at = n * (8 + SIZE)
                    assert abs(struct.unpack_from("<q", seen, at)[0] - n * 400000) <= 10, (engine, name, n)
                    assert colors(seen[at + 8:at + 8 + SIZE]) == colors(pictures[n * SIZE:(n + 1) * SIZE]), f"{engine}, {name}: picture {n}"
                played = json.loads(result.stderr.decode().strip().splitlines()[-1])["audio_frames"]
                if mode:
                    assert (root / "heard").read_bytes() == sound and not played, (engine, played)
                else:
                    assert played >= len(sound) // 4, (engine, played)
        print(f"{engine}: the streams hold the pictures and the sound of the film")


main()
