"""Independent little-endian BMP wire samples and encoded scanline checks."""
import struct

from native_runner import verify

colors = [(10, 20, 30), (40, 50, 60), (70, 80, 90), (101, 102, 103),
          (104, 105, 106), (107, 108, 109)]
alphas = [255, 96, 0, 32, 14, 254]


def bmp(depth=24, top_down=False, alpha=False):
    dib = 124 if alpha else 40
    offset = 14 + dib
    data = bytearray(offset)
    order = range(2) if top_down else reversed(range(2))
    for row in order:
        line = bytearray()
        for index in range(row * 3, row * 3 + 3):
            line.extend(colors[index])
            if depth == 32:
                line.append(alphas[index])
        data += line + b"\x7f" * (-len(line) % 4)
    struct.pack_into("<2sIII", data, 0, b"BM", len(data), 0, offset)
    struct.pack_into("<IiiHHIIiiII", data, 14, dib, 3, -2 if top_down else 2, 1, depth,
                     3 if alpha else 0, len(data) - offset, 4000, 2000, 0, 0)
    if alpha:
        struct.pack_into("<IIIII", data, 54, 0xff0000, 0xff00, 0xff, 0xff000000, 0x73524742)
    return data


def setup(folder):
    samples = {
        "rows": bmp(),
        "legacy": bmp(32, True),
        "alpha": bmp(32, True, True),
        "short": bmp()[:-1],
        "dimensions": bmp(),
        "overlap": bmp(32, False, True),
        "offset": bmp(),
        "compression": bmp(),
    }
    struct.pack_into("<I", samples["dimensions"], 22, 0x80000000)
    struct.pack_into("<I", samples["overlap"], 58, 0xff0000)
    struct.pack_into("<I", samples["offset"], 10, 0xfffffffe)
    struct.pack_into("<I", samples["compression"], 30, 1)
    for name, data in samples.items():
        (folder / f"{name}.bmp").write_bytes(data)
    return folder


def result(data):
    signature, length, reserved, offset = struct.unpack_from("<2sIII", data)
    if (signature, length, reserved, offset) != (b"BM", len(data), 0, 54):
        raise SystemExit("invalid BMP file header")
    info = struct.unpack_from("<IiiHHIIiiII", data, 14)
    if info != (40, 3, 2, 1, 24, 0, 24, 4000, 2000, 0, 0):
        raise SystemExit(f"unexpected DIB descriptor {info}")
    expected = b"".join(bytes(sum(colors[y:y + 3], ())) + b"\0\0\0" for y in (3, 0))
    if data[offset:] != expected:
        raise SystemExit("expected bottom-up BGR scanlines with zeroed DWORD padding")


verify("wic_bmp", result, setup=setup, callbacks=3)
