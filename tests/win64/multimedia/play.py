"""Run play.c and compare the pictures and the sound with what the film holds."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from samples import FRAMES, SIZE, avi, checksum, film, tone


def main():
    runner, fixture, scratch = sys.argv[1:]
    pictures, sound = film(), tone()
    movie = avi(pictures, sound)
    for engine in ("interp", "jit"):
        for mode, name, heard in ((0, "session", sound), (1, "player with a pause", sound), (2, "player from the middle", sound[len(sound) // 2:])):
            with tempfile.TemporaryDirectory(dir=scratch) as folder:
                root = Path(folder)
                (root / "film.avi").write_bytes(movie)
                result = subprocess.run([runner, "--engine", engine, "--prefix", folder, "--stats", "--arg", str(mode), fixture],
                                        stdin=subprocess.DEVNULL, capture_output=True, timeout=50)
                assert not result.returncode, f"{engine}, {name}: play.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
                stats = json.loads(result.stderr.decode().strip().splitlines()[-1])
                assert (stats["audio_frames"], stats["audio_checksum"]) == (len(heard) // 4, checksum(heard)), (name, stats)
                if mode == 0:
                    seen = (root / "seen").read_bytes()
                    assert len(seen) == FRAMES * (16 + SIZE), len(seen)
                    for n in range(FRAMES):
                        at = n * (16 + SIZE)
                        assert struct.unpack_from("<2q", seen, at) == (n * 400000, 400000), n
                        assert seen[at + 16:at + 16 + SIZE] == pictures[n * SIZE:(n + 1) * SIZE], f"picture {n}"
        print(f"{engine}: every picture and every frame of the sound arrived")


main()
