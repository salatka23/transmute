"""Play an MPEG-1 film made here through MCI with mpeg.c and compare every picture."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

WIDTH, HEIGHT, FRAMES, RATE = 160, 96, 25, 25
SOUND_RATE, SOUND_FRAME, SOUND_FRAMES = 48000, 384, 125
LUMA = ("100", "00", "01", "101", "110", "1110", "11110", "111110", "1111110")
CHROMA = ("00", "01", "10", "110", "1110", "11110", "111110", "1111110", "11111110")


class Bits:
    def __init__(self):
        self.text = []

    def add(self, value, count=0):
        self.text.append(value if isinstance(value, str) else format(value, f"0{count}b"))

    def done(self, fill="0"):
        text = "".join(self.text)
        text += fill * (-len(text) % 8)
        return int(text, 2).to_bytes(len(text) // 8, "big")


def colors(n):
    """Y, Cb and Cr of the right half of a picture that is stored with its own values."""
    return 40 + n * 7 % 170, 128 + (n * 11 % 60 - 30), 128 - (n * 5 % 40 - 20)


def level(bits, codes, change):
    size = abs(change).bit_length()
    bits.add(codes[size])
    if size:
        bits.add(change if change > 0 else change + (1 << size) - 1, size)


def coded(kind, n):
    """A picture whose left half comes from the pictures around it, unless it stands alone."""
    head = Bits()
    head.add(0x100, 32)
    head.add(n if n < 10 else (n - 10) % 12, 10)  # counted within its group
    head.add("IPB".index(kind) + 1, 3)
    head.add(0xffff, 16)
    if kind != "I":
        head.add("0001")  # whole pixels: no; vectors of the shortest range
    if kind == "B":
        head.add("0001")
    head.add("0")
    out = head.done()
    for row in range(HEIGHT // 16):
        bits = Bits()
        bits.add(0x101 + row, 32)
        bits.add(8, 5)
        bits.add("0")
        before = [128, 128, 128]
        for column in range(WIDTH // 16):
            bits.add("1")  # the next macroblock
            if kind == "B":  # the mean of the picture before and the one after, without movement
                bits.add("10" + "1111")
                continue
            if kind == "P" and column < WIDTH // 32:  # the picture before
                bits.add("001" + "11")
                before = [128, 128, 128]
                continue
            bits.add("1" if kind == "I" else "00011")
            for block in range(6):
                part = max(0, block - 3)
                value = colors(n)[part]
                level(bits, CHROMA if part else LUMA, value - before[part])
                before[part] = value
                bits.add("10")  # no other coefficients
        out += bits.done()
    return out


def film():
    """The coded pictures with their numbers, and Y, Cb and Cr of both halves of each as shown."""
    kinds = {n: "I" if n % 12 == 0 else "P" for n in range(0, FRAMES, 3)}
    assert FRAMES - 1 in kinds
    sequence = Bits()
    for value, count in ((0x1b3, 32), (WIDTH, 12), (HEIGHT, 12), (1, 4), (3, 4), (0x3ffff, 18), (1, 1), (20, 10), (0, 3)):
        sequence.add(value, count)
    sequence = sequence.done()
    pictures, shown, left = [], {}, None
    for n, kind in kinds.items():
        data = b""
        if kind == "I":  # the group is open: the two before its first picture need the last of the group before
            data = (sequence if n == 0 else b"") + struct.pack(">I", 0x1b8) + struct.pack(">I", 1 << 19 | (1 << 6 if n == 0 else 0))
            left = colors(n)
        pictures.append((n, data + coded(kind, n)))
        shown[n] = left, colors(n)
        for between in (n - 2, n - 1) if n else ():
            pictures.append((between, coded("B", between)))
            shown[between] = tuple(tuple((a + b + 1) // 2 for a, b in zip(x, y)) for x, y in zip(shown[n - 3], shown[n]))
    return pictures, [shown[n] for n in range(FRAMES)]


def tone():
    """Frames of layer I in which only one of the 32 bands is not silent."""
    bits = Bits()
    bits.add(0xffff44c0, 32)  # 128 kbit/s, 48 kHz, one channel
    for band in range(32):
        bits.add(3 if band == 2 else 0, 4)  # four bits for a sample
    bits.add(6, 6)  # half the full strength
    for _ in range(12):
        bits.add("1100")
    data = bits.done()
    return data + bytes(128 - len(data))


def stamp(mark, time):
    return bytes((mark << 4 | time >> 29 & 14 | 1, time >> 22 & 255, time >> 14 & 254 | 1, time >> 7 & 255, time << 1 & 254 | 1))


def system(pictures):
    """The film and the sound in packets of a system stream."""
    def packet(code, data, heads):
        return struct.pack(">IH", 0x100 | code, len(heads) + len(data)) + heads + data

    out, sound = b"", tone()
    for i, (n, data) in enumerate(pictures):
        clock = i * 3600
        out += struct.pack(">I", 0x1ba) + stamp(2, clock) + b"\x80\x27\x11"
        shown, decoded = 9000 + n * 3600, 9000 + (i - 1) * 3600
        half = len(data) // 2  # pictures do not end where packets do
        out += packet(0xe0, data[:half], stamp(3, shown) + stamp(1, decoded)) + packet(0xe0, data[half:], b"\x0f")
        first, last = i * SOUND_FRAMES // len(pictures), (i + 1) * SOUND_FRAMES // len(pictures)
        out += packet(0xc0, sound * (last - first), stamp(2, 9000 + first * SOUND_FRAME * 90000 // SOUND_RATE))
    return out + struct.pack(">I", 0x1b9)


def rgb(y, cb, cr):
    y, cb, cr = 1.164 * (y - 16), cb - 128, cr - 128
    return [max(0, min(255, v)) for v in (y + 2.017 * cb, y - 0.392 * cb - 0.813 * cr, y + 1.596 * cr)]


def check(data, shown, order):
    size = WIDTH * HEIGHT * 4
    assert len(data) == size * len(order), len(data)
    for i, n in enumerate(order):
        picture = data[i * size:(i + 1) * size]
        for half, wanted in enumerate(map(lambda c: rgb(*c), shown[n])):
            for y in range(0, HEIGHT, 5):
                for x in list(range(0, 76, 5)) if half == 0 else list(range(84, WIDTH, 5)):
                    at = (y * WIDTH + x) * 4
                    found = picture[at:at + 3]
                    assert max(abs(a - b) for a, b in zip(found, wanted)) < 6, f"picture {n} at {x}, {y}: {list(found)}, not {wanted}"


def main():
    runner, fixture, scratch = sys.argv[1:]
    pictures, shown = film()
    order = [*range(FRAMES), *reversed(range(FRAMES)), 13, 2, 23, 11, 12, 10]
    for engine in ("interp", "jit"):
        for mode, name, data, heard in ((0, "system stream", system(pictures), SOUND_FRAMES * SOUND_FRAME), (1, "video only", b"".join(d for _, d in pictures), 0)):
            with tempfile.TemporaryDirectory(dir=scratch) as folder:
                root = Path(folder)
                (root / "film.mpg").write_bytes(data)
                (root / "order").write_bytes(bytes(order))
                result = subprocess.run([runner, "--engine", engine, "--prefix", folder, "--stats", fixture],
                                        stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
                assert not result.returncode, f"{engine}, {name}: mpeg.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
                check((root / "seen").read_bytes(), shown, order)
                stats = json.loads(result.stderr.decode().strip().splitlines()[-1])
                # The decoder may keep what it needs to begin with.
                assert heard - 600 <= stats["audio_frames"] <= heard, (name, stats["audio_frames"])
        print(f"{engine}: {len(order)} pictures of each film are the ones that were asked for")


if __name__ == "__main__":
    main()
