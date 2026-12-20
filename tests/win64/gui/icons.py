"""Generate independent DIB and PNG Win32 icons and malformed variants."""
from pathlib import Path
import struct
import sys
import zlib


def resource(index, payload, kind=2):
    kind = kind if index else 0
    prefix = struct.pack("<IIHHHHIHHII", len(payload), 32, 0xffff, kind, 0xffff, index,
                         0, 0x30 if index else 0, 0x409 if index else 0, 0, 0)
    return prefix + payload + bytes(-len(payload) % 4)


def icon():
    # 2x2 XOR image and 2x2 AND mask. The top-left pixel is transparent.
    info = struct.pack("<IiiHHIIiiII", 40, 2, 4, 1, 32, 0, 16, 0, 0, 0, 0)
    colors = struct.pack("<IIII", 0xff00ff00, 0xff0000ff, 0, 0xffff0000)
    return info + colors + bytes([0] * 4 + [128, 0, 0, 0])


def png():
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    # Transparent, red, half-green, blue in reading order. Each scan line
    # starts with a filter byte of zero. All source pixels are straight RGBA.
    top = bytes([0] + [0, 0, 0, 0] * 8 + [255, 0, 0, 255] * 8)
    bottom = bytes([0] + [0, 255, 0, 128] * 8 + [0, 0, 255, 255] * 8)
    info = struct.pack(">IIBBBBB", 16, 16, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", info) +
            chunk(b"IDAT", zlib.compress(top * 8 + bottom * 8)) + chunk(b"IEND", b""))


def group(*entries):
    return struct.pack("<HHH", 0, 1, len(entries)) + b"".join(
        struct.pack("<BBBBHHIH", size, size, 0, 0, 1, 32, len(data), index)
        for size, data, index in entries)


if __name__ == "__main__":
    assert sys.argv[1] == "--make-resource"
    dib = (2, icon(), 11)
    image = png()
    valid = (16, image, 12)
    truncated = (16, image[:-3], 13)
    corrupt = (16, image[:-1] + bytes([image[-1] ^ 1]), 14)
    wrong_size = (32, image, 12)
    raw = b"".join(resource(index, data, 3) for _, data, index in (dib, valid, truncated, corrupt))
    groups = [group(dib), group(dib)[:-1], group(valid), group(truncated), group(corrupt),
              group(wrong_size), group(dib, valid)]
    Path(sys.argv[2]).write_bytes(resource(0, b"") + raw + b"".join(
        resource(i, data, 14) for i, data in enumerate(groups, 100)))
