"""Check the files that files.c writes with readers of our own."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

RATE, SAMPLES, WIDTH, HEIGHT, FRAMES = 8000, 4000, 32, 24, 10
STEPS = [int(v) for v in """7 8 9 10 11 12 13 14 16 17 19 21 23 25 28 31 34 37 41 45 50 55 60 66 73 80 88 97 107 118 130 143
157 173 190 209 230 253 279 307 337 371 408 449 494 544 598 658 724 796 876 963 1060 1166 1282 1411 1552 1707 1878 2066 2272
2499 2749 3024 3327 3660 4026 4428 4871 5358 5894 6484 7132 7845 8630 9493 10442 11487 12635 13899 15289 16818 18500 20350
22385 24623 27086 29794 32767""".split()]
INDEX = (-1, -1, -1, -1, 2, 4, 6, 8)


def triangle():
    out = []
    for i in range(SAMPLES):
        phase = i % 40
        value = (phase * 2 - 20 if phase < 20 else 60 - phase * 2) * i
        out.append(int(value / 4))
    return out


def chunks(data):
    at = 0
    while at + 8 <= len(data):
        kind, size = data[at:at + 4], struct.unpack_from("<I", data, at + 4)[0]
        assert at + 8 + size <= len(data), "a chunk ends after its parent"
        yield kind, data[at + 8:at + 8 + size]
        at += 8 + size + (size & 1)
    assert at == len(data), "stray bytes after the last chunk"


def wave(path):
    data = path.read_bytes()
    (kind, body), = chunks(data)
    assert kind == b"RIFF" and body[:4] == b"WAVE"
    parts = dict(chunks(body[4:]))
    return parts[b"fmt "], parts[b"data"]


def ima(data, block, per_block):
    out = []
    for start in range(0, len(data), block):
        part = data[start:start + block]
        value, index = struct.unpack_from("<hB", part)
        decoded = [value]
        for byte in part[4:]:
            for code in (byte & 15, byte >> 4):
                step = STEPS[index]
                change = (step >> 3) + (step >> 2) * (code & 1) + (step >> 1) * (code >> 1 & 1) + step * (code >> 2 & 1)
                value = max(-32768, min(32767, value - change if code & 8 else value + change))
                index = max(0, min(88, index + INDEX[code & 7]))
                decoded.append(value)
        out += decoded[:per_block]
    return out


def picture(n):
    return [[(255, 0, 0) if 2 * n <= x < 2 * n + 8 and 8 <= y < 16 else (0, y * 10, x * 8) for x in range(WIDTH)]
            for y in range(HEIGHT)]


def video1(data, frame):
    # Microsoft Video 1 with 16 bits per pixel, over the previous frame.
    words = struct.unpack(f"<{len(data) // 2}H", data)
    at = skip = 0

    def color(v):
        return tuple((c << 3 | c >> 2) for c in (v >> 10 & 31, v >> 5 & 31, v & 31))

    for block in range(WIDTH * HEIGHT // 16):
        if skip:
            skip -= 1
            continue
        code = words[at]
        at += 1
        if code >> 10 == 0x21:
            skip = (code & 0x3ff) - 1
            continue
        if code >> 15:
            colors = [color(code)] * 8
        elif words[at] >> 15:
            colors = [color(v) for v in words[at:at + 8]]
            at += 8
        else:
            colors = [color(v) for v in words[at:at + 2]] * 4
            at += 2
        for i in range(16):
            x, y = i % 4, i // 4
            chosen = colors[(y // 2 * 2 + x // 2) * 2 + (0 if code >> i & 1 or code >> 15 else 1)]
            frame[block // (WIDTH // 4) * 4 + y][block % (WIDTH // 4) * 4 + x] = chosen
    assert at == len(words), "the picture has more data than blocks"


def check(root):
    sound = struct.pack(f"<{SAMPLES}h", *triangle())
    fmt, data = wave(root / "pcm.wav")
    assert fmt == struct.pack("<HHIIHH", 1, 1, RATE, 2 * RATE, 2, 16) and data == sound

    fmt, data = wave(root / "ima.wav")
    tag, channels, rate, average, block, bits, extra, per_block = struct.unpack("<HHIIHHHH", fmt)
    assert (tag, channels, rate, bits, extra) == (0x11, 1, RATE, 4, 2)
    assert per_block == (block - 4) * 2 + 1 and average == rate * block // per_block
    decoded = ima(data, block, per_block)
    _, ours = wave(root / "decoded.wav")
    assert struct.pack(f"<{len(decoded)}h", *decoded) == ours, "the two decoders differ"

    (kind, body), = chunks((root / "movie.avi").read_bytes())
    assert kind == b"RIFF" and body[:4] == b"AVI "
    parts = [(k, d[:4], d[4:]) if k == b"LIST" else (k, None, d) for k, d in chunks(body[4:])]
    header = next(d for k, t, d in parts if t == b"hdrl")
    main = next(d for k, d in chunks(header) if k == b"avih")
    assert struct.unpack_from("<10I", main)[0] == 100000 and struct.unpack_from("<10I", main)[4] == FRAMES
    movie = list(chunks(next(d for k, t, d in parts if t == b"movi")))
    index = next(d for k, t, d in parts if k == b"idx1")
    keys = [struct.unpack_from("<I", index, i + 4)[0] & 0x10 for i in range(0, len(index), 16) if index[i:i + 4] == b"00dc"]
    assert len(index) // 16 == len(movie) and keys == [16, 0, 0, 0, 0] * 2
    assert b"".join(d for k, d in movie if k == b"01wb") == sound
    pictures = [d for k, d in movie if k == b"00dc"]
    assert len(pictures) == FRAMES and sum(map(len, pictures)) < WIDTH * HEIGHT * 3 * FRAMES // 5
    frame, worst = [[(0, 0, 0)] * WIDTH for _ in range(HEIGHT)], 0
    for n, data in enumerate(pictures):
        video1(data, frame)
        wanted = picture(n)
        error = sum((a - b) ** 2 for y in range(HEIGHT) for x in range(WIDTH) for a, b in zip(frame[y][x], wanted[y][x]))
        worst = max(worst, error / (WIDTH * HEIGHT * 3))
    assert worst < 200, f"mean square error {worst}"
    return worst


def main():
    runner, fixture, scratch = sys.argv[1:]
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            result = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", "--audio", "instant", fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
            if result.returncode:
                raise SystemExit(f"{engine}: guest line {result.returncode}: {result.stderr[-600:]!r}")
            worst = check(Path(root))
        stats = json.loads(result.stderr.splitlines()[-1])
        # Half a second of ADPCM in whole blocks, a tenth again, and the PCM.
        assert stats["audio_frames"] >= 2 * SAMPLES + RATE // 10, stats["audio_frames"]
        print(f"media files {engine}: WAV, IMA ADPCM and Video 1 verified, worst picture error {worst:.1f}")


if __name__ == "__main__":
    main()
