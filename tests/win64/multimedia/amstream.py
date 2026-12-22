"""Run amstream.c and compare the pictures and the sound with what the film holds."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

import mpeg
from samples import FRAMES, SIZE, avi, film, tone, turned


def colors(picture):
    """Without the byte that no one uses."""
    return bytes(b for i, b in enumerate(picture) if i % 4 != 3)


def main():
    runner, fixture, scratch = sys.argv[1:]
    pictures, sound = film(), tone()
    coded, halves = mpeg.film()
    movies = {"AVI": (avi(pictures, sound), FRAMES, len(sound) // 4), "MPEG": (mpeg.system(coded), mpeg.FRAMES, mpeg.SOUND_FRAMES * mpeg.SOUND_FRAME)}
    pictures = turned(pictures)  # surfaces begin with the top row
    for engine in ("interp", "jit"):
        for kind, mode in (("AVI", 0), ("AVI", 1), ("MPEG", 0), ("MPEG", 1)):
            movie, frames, sound_frames = movies[kind]
            name = f"{engine}, {kind}, {('player', 'reader')[mode]}"
            with tempfile.TemporaryDirectory(dir=scratch) as folder:
                root = Path(folder)
                (root / "film.avi").write_bytes(movie)
                result = subprocess.run([runner, "--engine", engine, "--prefix", folder, "--stats", "--arg", str(mode), fixture],
                                        stdin=subprocess.DEVNULL, capture_output=True, timeout=50)
                assert not result.returncode, f"{name}: amstream.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
                seen, step = (root / "seen").read_bytes(), 8 + SIZE
                times = [struct.unpack_from("<q", seen, at)[0] for at in range(0, len(seen), step)]
                assert len(times) == frames and all(abs(t - times[0] - n * 400000) <= 10 for n, t in enumerate(times)), (name, times)
                assert kind == "MPEG" or abs(times[0]) <= 10, (name, times[0])
                shown = [seen[n * step + 8:(n + 1) * step] for n in range(frames)]
                if kind == "MPEG":
                    mpeg.check(b"".join(shown), halves, range(frames))
                else:
                    for n, picture in enumerate(shown):
                        assert colors(picture) == colors(pictures[n * SIZE:(n + 1) * SIZE]), f"{name}: picture {n}"
                played = json.loads(result.stderr.decode().strip().splitlines()[-1])["audio_frames"]
                if mode:
                    heard = (root / "heard").read_bytes()
                    assert not played and (heard == sound if kind == "AVI" else len(heard) == 2 * sound_frames), (name, played, len(heard))
                else:
                    assert played >= sound_frames, (name, played)
        print(f"{engine}: the streams hold the pictures and the sound of the films")


main()
