"""The tone and the film that the media fixtures get, and checks of what is left of them."""

from array import array
import math
import struct

WIDTH, HEIGHT, FRAMES = 160, 96, 20
SIZE = WIDTH * HEIGHT * 4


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
    # The converter stops at the last frame, not after it. The coders may add
    # no more than a few packets of delay.
    assert 47999 <= len(samples) <= 48000 + 4 * 1115, len(samples)
    middle = samples[9600:38400]
    found = [level(middle, 48000, f) * 32768 for f in (440, 1000, 700, 3000)]
    # One channel is made of both.
    assert abs(found[0] / found[1] - 1.5) < 0.05 and found[0] > 4000 and max(found[2:]) < 60, found


def turned(film):
    """The same with the other row first."""
    size = WIDTH * HEIGHT * 4
    return b"".join(film[n * size + y * WIDTH * 4:n * size + (y + 1) * WIDTH * 4]
                    for n in range(len(film) // size) for y in reversed(range(HEIGHT)))


def check_film(given, got):
    assert len(got) == len(given), len(got)
    size = WIDTH * HEIGHT * 4
    for n in range(FRAMES):
        a, b = given[n * size:(n + 1) * size], got[n * size:(n + 1) * size]
        error = sum((a[i + c] - b[i + c]) ** 2 for i in range(0, size, 4) for c in range(3)) / (size * 3 / 4)
        assert error < 60, f"picture {n}: mean square error {error}"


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


def checksum(data, value=14695981039346656037):
    for byte in data:
        value = (value ^ byte) * 1099511628211 & 0xffffffffffffffff
    return value
