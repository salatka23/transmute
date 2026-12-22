"""Compare what codecs.c sends through transforms with what comes out."""

from array import array
import math
from pathlib import Path
import subprocess
import sys
import tempfile

WIDTH, HEIGHT, FRAMES = 160, 96, 20


def tone():
    """One second: 440 Hz to the left, 1000 Hz to the right."""
    out = array("h")
    for i in range(44100):
        out.append(int(9000 * math.sin(2 * math.pi * 440 * i / 44100)))
        out.append(int(6000 * math.sin(2 * math.pi * 1000 * i / 44100)))
    return out.tobytes()


def film():
    """A bright block that moves over a gradient. Rows are stored from the bottom up."""
    out = []
    for n in range(FRAMES):
        for y in reversed(range(HEIGHT)):
            row = bytearray()
            for x in range(WIDTH):
                inside = 4 * n <= x < 4 * n + 32 and 24 <= y < 56
                row += bytes((40, 60, 230, 0) if inside else (x, 80 + y // 2, 100, 0))
            out.append(bytes(row))
    return b"".join(out)


def level(samples, rate, frequency):
    """The strength of one frequency."""
    step = 2 * math.pi * frequency / rate
    real = sum(s * math.cos(step * i) for i, s in enumerate(samples))
    imaginary = sum(s * math.sin(step * i) for i, s in enumerate(samples))
    return 2 * math.hypot(real, imaginary) / len(samples)


def check_sound(data):
    samples = array("f", data)
    # The coders may add no more than a few packets of delay.
    assert 48000 <= len(samples) <= 48000 + 4 * 1115, len(samples)
    middle = samples[9600:38400]
    found = [level(middle, 48000, f) * 32768 for f in (440, 1000, 700, 3000)]
    # One channel is made of both.
    assert abs(found[0] / found[1] - 1.5) < 0.05 and found[0] > 4000 and max(found[2:]) < 60, found


def check_film(given, got):
    assert len(got) == len(given), len(got)
    size = WIDTH * HEIGHT * 4
    for n in range(FRAMES):
        a, b = given[n * size:(n + 1) * size], got[n * size:(n + 1) * size]
        error = sum((a[i + c] - b[i + c]) ** 2 for i in range(0, size, 4) for c in range(3)) / (size * 3 / 4)
        assert error < 60, f"picture {n}: mean square error {error}"


def main():
    runner, fixture, scratch = sys.argv[1:]
    sound, pictures = tone(), film()
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as folder:
            root = Path(folder)
            (root / "tone.pcm").write_bytes(sound)
            (root / "film.rgb").write_bytes(pictures)
            result = subprocess.run([runner, "--engine", engine, "--prefix", folder, fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
            assert not result.returncode, f"{engine}: codecs.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
            assert result.stdout == b"sound and pictures\n", result.stdout
            check_sound((root / "tone.out").read_bytes())
            check_film(pictures, (root / "film.out").read_bytes())
        print(f"{engine}: a tone and {FRAMES} pictures come back")


main()
