"""Run play.c and compare the pictures and the sound with what the film holds."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from samples import FRAMES, HEIGHT, WIDTH, film, tone

SIZE = WIDTH * HEIGHT * 4


def chunk(kind, data):
    return kind + struct.pack("<I", len(data)) + data + b"\0" * (len(data) & 1)


def listed(kind, *parts):
    return chunk(b"LIST", kind + b"".join(parts))


def avi(pictures, sound):
    """An AVI file with uncompressed pictures, 25 a second, and PCM sound."""
    def header(kind, scale, rate, length, size):
        return chunk(b"strh", struct.pack("<4s4sIHHIIIIIIII4H", kind, b"\0" * 4, 0, 0, 0, 0, scale, rate, 0, length, size, 0xffffffff,
                                          4 if kind == b"auds" else 0, 0, 0, WIDTH, HEIGHT))

    count = len(pictures) // SIZE
    main = struct.pack("<14I", 40000, 25 * SIZE + 176400, 0, 0x10, count, 0, 2, SIZE, WIDTH, HEIGHT, 0, 0, 0, 0)
    shape = struct.pack("<IiiHHIIiiII", 40, WIDTH, HEIGHT, 1, 32, 0, SIZE, 0, 0, 0, 0)
    head = listed(b"hdrl", chunk(b"avih", main),
                  listed(b"strl", header(b"vids", 1, 25, count, SIZE), chunk(b"strf", shape)),
                  listed(b"strl", header(b"auds", 4, 176400, len(sound) // 4, 17640), chunk(b"strf", struct.pack("<HHIIHHH", 1, 2, 44100, 176400, 4, 16, 0))))
    # Forty milliseconds of each at a time.
    body, index, at = b"", b"", 4
    for n in range(max(count, (len(sound) + 7055) // 7056)):
        for kind, data, flags in ((b"00db", pictures[n * SIZE:(n + 1) * SIZE], 0x10), (b"01wb", sound[n * 7056:(n + 1) * 7056], 0x10)):
            if data:
                index += struct.pack("<4sIII", kind, flags, at, len(data))
                body += chunk(kind, data)
                at += 8 + len(data) + (len(data) & 1)
    data = head + listed(b"movi", body) + chunk(b"idx1", index)
    return b"RIFF" + struct.pack("<I", len(data) + 4) + b"AVI " + data


def checksum(data):
    value = 14695981039346656037
    for byte in data:
        value = (value ^ byte) * 1099511628211 & 0xffffffffffffffff
    return value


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
