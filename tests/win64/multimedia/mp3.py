"""Decode MP3 frames made here with mp3.c, and check how much sound comes out and which."""

from array import array
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile

RATE, SAMPLES, FRAMES, LINE = 44100, 1152, 60, 27
FREQUENCY = (LINE + 0.5) * RATE / 1152


def frame():
    """One of the 576 lines of the spectrum is not zero, in both halves of the frame."""
    main = "1" * (LINE // 2) + "001" + "0"  # table 1: pairs of zeros, then 0 and 1, and its sign
    half = (format(len(main), "012b") + format(LINE // 2 + 1, "09b") + format(196, "08b")  # size, pairs, gain
            + "0000" + "0" + "00001" * 3 + "0111" + "010" + "000")
    assert len(half) == 59
    text = "1111111111111011" + "01010000" + "11000100" + "0" * 18 + half * 2 + main * 2
    data = int(text + "0" * (-len(text) % 8), 2).to_bytes((len(text) + 7) // 8, "big")
    return data + bytes(208 - len(data))  # 64 kbit/s, 44.1 kHz, one channel


def check(name, data, rate, wanted):
    samples = array("h", data)
    assert abs(len(samples) - wanted) <= (0 if rate == RATE else 2), (name, len(samples), wanted)
    middle = samples[len(samples) // 4:len(samples) * 3 // 4]
    crossings = sum((a < 0) != (b < 0) for a, b in zip(middle, middle[1:]))
    found = crossings * rate / 2 / len(middle)
    strength = math.sqrt(sum(s * s for s in middle) / len(middle))
    assert abs(found / FREQUENCY - 1) < 0.05, f"{name}: {found} Hz, not {FREQUENCY}"
    assert strength > 300, (name, strength)
    return strength


def main():
    runner, fixture, scratch = sys.argv[1:]
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as folder:
            root = Path(folder)
            (root / "tune.mp3").write_bytes(frame() * FRAMES)
            result = subprocess.run([runner, "--engine", engine, "--prefix", folder, "--stats", fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
            assert not result.returncode, f"{engine}: mp3.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
            whole = check("whole", (root / "whole").read_bytes(), RATE, FRAMES * SAMPLES)
            half = check("half", (root / "half").read_bytes(), RATE // 2, FRAMES * SAMPLES // 2)
            assert abs(half / whole - 1) < 0.02, (whole, half)
            stats = json.loads(result.stderr.decode().strip().splitlines()[-1])
            # A player may leave out the delay of the decoder.
            assert (FRAMES - 1) * SAMPLES <= stats["audio_frames"] <= FRAMES * SAMPLES, stats["audio_frames"]
        print(f"{engine}: {FRAMES} frames decoded at both rates, strength {whole:.0f}, and played")


if __name__ == "__main__":
    main()
