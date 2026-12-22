"""Run wasapi.c and compare the offline output with what it must have played."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

seed = 1


def noise(count):
    global seed
    out = []
    for _ in range(count):
        seed = (seed * 1103515245 + 12345) & 0xffffffff
        out.append(seed >> 16)
    return [v - 0x10000 if v & 0x8000 else v for v in out]


def checksum(frames):
    value = 14695981039346656037
    for byte in b"".join(struct.pack("<2h", *(round(v) for v in f)) for f in frames):
        value = (value ^ byte) * 1099511628211 & 0xffffffffffffffff
    return value


def main():
    runner, fixture, scratch = sys.argv[1:]
    sound = noise(60000)
    frames = [(a / 4, b / 8) for a, b in zip(sound[::2], sound[1::2])]
    frames += [(v, v) for v in noise(4000)]
    # Silence of a muted session: 4000 frames at 48000 Hz have this many places at 44100 Hz.
    frames += [(0, 0)] * (3999 * 44100 // 48000 + 1)
    noise(8000)  # what the muted session was given
    # An exclusive stream: 40 buffers, not touched by any volume.
    alone = noise(2 * 40 * 441)
    frames += list(zip(alone[::2], alone[1::2]))
    expected = checksum(frames)
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            result = subprocess.run([runner, "--engine", engine, "--prefix", str(Path(root, "prefix")), "--stats", fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=50)
        assert not result.returncode, f"{engine}: wasapi.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
        stats = json.loads(result.stderr.decode().strip().splitlines()[-1])
        assert (stats["audio_frames"], stats["audio_checksum"]) == (len(frames), expected), (stats, len(frames), expected)
        print(f"{engine}: {len(frames)} frames reached the output, sample for sample")


main()
