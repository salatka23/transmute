"""Verify PNG framing, CRCs, row predictors and exact guest-generated pixels."""
import struct
import zlib
from native_runner import verify


def check(condition, message):
    if not condition:
        raise ValueError(message)


def parse(data, expected):
    check(data[:8] == b"\x89PNG\r\n\x1a\n", "bad PNG signature")
    position = 8
    width, height = len(expected[0]), len(expected)
    compressed = bytearray()
    header = False
    dpi = False
    while True:
        length, kind = struct.unpack_from(">I4s", data, position)
        payload = data[position + 8:position + 8 + length]
        crc, = struct.unpack_from(">I", data, position + 8 + length)
        check(zlib.crc32(kind + payload) == crc, f"invalid {kind!r} CRC")
        position += 12 + length
        if kind == b"IHDR":
            check(not header and position == 33, "missing or duplicate IHDR")
            check(struct.unpack(">IIBBBBB", payload) == (width, height, 8, 6, 0, 0, 0), "unexpected PNG header")
            header = True
        elif kind == b"IDAT":
            compressed += payload
        elif kind == b"pHYs":
            x, y, unit = struct.unpack(">IIB", payload)
            dpi = unit == 1 and all(abs(v * 0.0254 - 96) < 0.03 for v in (x, y))
        elif kind == b"IEND":
            check(not payload and position == len(data), "unexpected trailing data")
            break
    check(header and dpi, "missing IHDR or 96 dpi physical dimensions")
    stride = 4 * width
    decoder = zlib.decompressobj()
    raw = decoder.decompress(compressed, height * (1 + stride) + 1)
    check(decoder.eof and not decoder.unused_data and len(raw) == height * (1 + stride), "unexpected raw size")
    previous = bytearray(stride)
    for y, row in enumerate(expected):
        start = y * (stride + 1)
        mode = raw[start]
        check(mode <= 4, "invalid filter")
        reconstructed = bytearray(raw[start + 1:start + 1 + stride])
        for i, value in enumerate(reconstructed):
            left = reconstructed[i - 4] if i >= 4 else 0
            above = previous[i]
            corner = previous[i - 4] if i >= 4 else 0
            prediction = left + above - corner
            paeth = min((left, above, corner), key=lambda v: abs(prediction - v))
            predictor = (0, left, above, (left + above) // 2, paeth)[mode]
            reconstructed[i] = (value + predictor) % 256
        check(reconstructed == b"".join(row), f"wrong pixels on scanline {y}: {reconstructed.hex()}")
        previous = reconstructed


def validate(output):
    picture = [[bytes(pixel) for pixel in row] for row in [
        [(255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255)],
        [(18, 52, 86, 255), (51, 102, 153, 128), (77, 66, 55, 0)]]]
    for first in (0, 1):
        length, = struct.unpack_from("<I", output)
        check(40 < length <= 4096, "PNG length outside expected range")
        parse(output[4:length + 4], [row[first:] for row in picture])
        output = output[length + 4:]
    check(not output, "unexpected trailing stdout")


if __name__ == "__main__":
    verify("wic_encode", validate, callbacks=12)
