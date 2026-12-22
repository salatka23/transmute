"""Run dsound.c and compare the offline output with what it must have played."""

import json
import math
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
    return out


def words(count):
    return [v - 0x10000 if v & 0x8000 else v for v in noise(count)]


def stretch(samples, step):
    """Every `step` frames, straight lines between them."""
    out, at = [], 0
    while at < len(samples):
        whole = int(at)
        after = samples[min(whole + 1, len(samples) - 1)]
        out.append(tuple(round(a + (at - whole) * (b - a)) for a, b in zip(samples[whole], after)))
        at += step
    return out


def loudness(hundredths):
    return math.pow(10, hundredths / 2000)


def played():
    data = words(6000)
    plain = list(zip(data[::2], data[1::2]))
    out = list(plain)
    slow = [((v & 0xff ^ 0x80) << 8) for v in noise(1000)]
    slow = [v - 0x10000 if v & 0x8000 else v for v in slow]
    out += stretch([(v, v) for v in slow], 0.5)
    data = words(2000)
    left, right = loudness(-600), loudness(-600) * loudness(-1000)
    out += [(round(a * left), round(b * right)) for a, b in zip(data[::2], data[1::2])]
    out += stretch([(v, v) for v in words(1000)], 2)
    out += plain[1000:]
    out += [(round(v / 4), round(v / 4)) for v in words(1000)]
    out += [(v, v) if i % 100 < 50 else (0, 0) for i, v in enumerate(words(1000))]
    return out


def checksum(frames):
    value = 14695981039346656037
    for byte in b"".join(struct.pack("<hh", *f) for f in frames):
        value = (value ^ byte) * 1099511628211 & 0xffffffffffffffff
    return value


def main():
    runner, fixture, scratch = sys.argv[1:]
    frames = played()
    expected = checksum(frames)
    for engine in ("interp", "jit"):
        for arguments in ([], ["clock"]):
            with tempfile.TemporaryDirectory(dir=scratch) as root:
                result = subprocess.run([runner, "--engine", engine, "--prefix", str(Path(root, "prefix")), "--stats", fixture, *arguments],
                                        stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
            assert not result.returncode, f"{engine}: dsound.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
            stats = json.loads(result.stderr.decode().strip().splitlines()[-1])
            if arguments:
                assert stats["audio_frames"] > len(frames) + 0.3 * 44100, stats
            else:
                assert (stats["audio_frames"], stats["audio_checksum"]) == (len(frames), expected), (stats, len(frames), expected)
        print(f"{engine}: {len(frames)} frames reached the output, sample for sample")


main()
