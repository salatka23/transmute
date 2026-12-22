"""Run xaudio2.c and compare the offline output with what it must have played."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

seed = 1
PASS = 441  # frames that the engine makes at once


def noise(count):
    global seed
    out = []
    for _ in range(count):
        seed = (seed * 1103515245 + 12345) & 0xffffffff
        out.append(seed >> 16)
    return [v - 0x10000 if v & 0x8000 else v for v in out]


def pairs(data):
    return list(zip(data[::2], data[1::2]))


def stretch(samples, step):
    """Every `step` samples, straight lines between them."""
    out, at = [], 0
    while at < len(samples):
        whole = int(at)
        after = samples[min(whole + 1, len(samples) - 1)]
        out.append(samples[whole] + (at - whole) * (after - samples[whole]))
        at += step
    return out


def passes(frames):
    """Sound fills whole passes, with silence at the end."""
    frames = list(frames)
    return frames + [(0, 0)] * (-len(frames) % PASS)


def played(old):
    first, second, third = noise(2000), noise(1000), noise(1000)
    stereo = pairs(first)
    out = passes(stereo[:600] + pairs(second))
    out += passes(stereo[100:250] + stereo[50:250] * 2 + stereo[250:300])
    out += passes((v, v) for v in stretch(second, 0.5))
    out += passes((v, v) for v in stretch(second, 2))
    mixed = [((a * 0.5 + b * 0.25) * 0.5, b * 0.5) for a, b in stereo]
    if not old:
        mixed = [(b, a) for a, b in mixed]
    out += passes((a + v * 0.25, b + v * 0.25) for (a, b), v in zip(mixed, third))
    return out


def checksum(frames):
    limited = [max(-32768, min(32767, round(v))) for f in frames for v in f]
    value = 14695981039346656037
    for byte in struct.pack(f"<{len(limited)}h", *limited):
        value = (value ^ byte) * 1099511628211 & 0xffffffffffffffff
    return value


def main():
    runner, fixture, scratch = sys.argv[1:]
    frames = played(False) + played(True)
    expected = checksum(frames)
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            result = subprocess.run([runner, "--engine", engine, "--prefix", str(Path(root, "prefix")), "--stats", fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
        assert not result.returncode, f"{engine}: xaudio2.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
        stats = json.loads(result.stderr.decode().strip().splitlines()[-1])
        assert (stats["audio_frames"], stats["audio_checksum"]) == (len(frames), expected), (stats, len(frames), expected)
        print(f"{engine}: {len(frames)} frames reached the output, sample for sample")


main()
