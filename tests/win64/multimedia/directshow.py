"""Run directshow.c and compare the pictures, the sound and the copy with what the film holds."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from samples import FRAMES, SIZE, avi, checksum, film, tone


def colors(picture):
    """Without the byte that no one uses."""
    return bytes(b for i, b in enumerate(picture) if i % 4 != 3)


def streams(data):
    """What the chunks of each stream of an AVI file hold, one after the other."""
    found = {}

    def walk(at, end, inside):
        while at + 8 <= end:
            kind, size = struct.unpack_from("<4sI", data, at)
            assert at + 8 + size <= end, (kind, size)
            if kind in (b"RIFF", b"LIST"):
                walk(at + 12, at + 8 + size, data[at + 8:at + 12])
            elif inside in (b"movi", b"rec ") and kind[:2].isdigit():
                found[kind[:2]] = found.get(kind[:2], b"") + data[at + 8:at + 8 + size]
            at += 8 + size + (size & 1)

    walk(0, len(data), b"")
    return [found[k] for k in sorted(found)]


def same_sound(name, stats, sound):
    """The sound renderer starts a moment before the stream and stops a moment after it."""
    prime, frames, rest = 1099511628211, stats["audio_frames"], stats["audio_frames"] - len(sound) // 4
    if not sound:
        assert not frames, (name, frames)
        return True
    assert 0 <= rest < 11025, (name, frames)
    for before in range(min(rest, 441), -1, -1):
        found = checksum(sound, 14695981039346656037 * pow(prime, 4 * before, 1 << 64) % (1 << 64)) * pow(prime, 4 * (rest - before), 1 << 64)
        if found % (1 << 64) == stats["audio_checksum"]:
            return True
    return False


def play(runner, fixture, engine, mode, name, heard, folder, movie, pictures, sound):
    """False when the sound was not played without a gap; everything else must be right."""
    root = Path(folder)
    (root / "film.avi").write_bytes(movie)
    result = subprocess.run([runner, "--engine", engine, "--prefix", folder, "--stats", "--arg", str(mode), fixture],
                            stdin=subprocess.DEVNULL, capture_output=True, timeout=50)
    assert not result.returncode, f"{engine}, {name}: directshow.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
    stats = json.loads(result.stderr.decode().strip().splitlines()[-1])
    if not same_sound(name, stats, heard):
        return False
    if mode == 1:
        assert colors((root / "still").read_bytes()) == colors(pictures[12 * SIZE:13 * SIZE]), "still picture"
    elif mode == 2:
        seen = (root / "seen").read_bytes()
        assert len(seen) == FRAMES * (8 + SIZE), len(seen)
        for n in range(FRAMES):
            at = n * (8 + SIZE)
            assert abs(struct.unpack_from("<d", seen, at)[0] - n / 25) < 1e-6, n
            assert seen[at + 8:at + 8 + SIZE] == pictures[n * SIZE:(n + 1) * SIZE], f"picture {n}"
    elif mode == 3:
        written = streams((root / "copy.avi").read_bytes())
        assert sorted(map(len, written)) == sorted((len(pictures), len(sound))), list(map(len, written))
        assert pictures in written and sound in written
    return True


def main():
    runner, fixture, scratch = sys.argv[1:]
    pictures, sound = film(), tone()
    movie = avi(pictures, sound)
    for engine in ("interp", "jit"):
        for mode, name, heard in ((0, "player", sound), (1, "from the middle", sound[len(sound) // 2:]), (2, "grabber", sound), (3, "copy", b"")):
            # Playback is in real time: on a busy machine the renderer can start
            # late and leave out what it missed. Then the film is played again.
            for attempt in range(3):
                with tempfile.TemporaryDirectory(dir=scratch) as folder:
                    if play(runner, fixture, engine, mode, name, heard, folder, movie, pictures, sound):
                        break
                print(f"{engine}, {name}: the sound had a gap, attempt {attempt + 1}")
            else:
                raise AssertionError(f"{engine}, {name}: the sound changed in every attempt")
        print(f"{engine}: the pictures, the sound and the copy are what the film holds")


main()
