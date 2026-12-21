"""Independent JPEG samples and DC/AC coefficient checks from ITU-T T.81."""
import struct

from native_runner import verify


def segment(marker, data):
    return bytes((255, marker)) + struct.pack(">H", len(data) + 2) + data


def sample(samples):
    # One 8x8 block per component, no subsampling. DC quantizer of 8
    # makes the encoded coefficient exactly component minus 128.
    data = b"\xff\xd8"
    data += segment(0xe0, b"JFIF\0\x01\x01\x01\0x\0P\0\0")
    data += segment(0xfe, b"metadata must not affect pixels")
    data += segment(0xdb, b"\0\x08" + bytes([1]) * 63)
    frame = struct.pack(">BHHB", 8, 8, 8, len(samples))
    scan = bytes([len(samples)])
    bits = ""
    for index, value in enumerate(samples, 1):
        frame += bytes([index, 0x11, 0])
        scan += bytes([index, 0])
        delta = value - 128
        n = abs(delta).bit_length()
        bits += f"{n:04b}"
        if n:
            code = delta if delta >= 0 else (1 << n) - 1 + delta
            bits += format(code, f"0{n}b")
        bits += "0"  # AC end of block
    bits += "1" * (-len(bits) % 8)
    data += segment(0xc0, frame)
    # DC categories 0..8 use four-bit codes. AC has only the EOB symbol.
    dc = bytes([0, 0, 0, 0, 9]) + bytes(12) + bytes(range(9))
    ac = bytes([16, 1]) + bytes(16)
    data += segment(0xc4, dc + ac)
    data += segment(0xda, scan + b"\0\x3f\0")
    data += int(bits, 2).to_bytes(len(bits) // 8, "big").replace(b"\xff", b"\xff\0")
    return data + b"\xff\xd9"


def setup(folder):
    # JFIF YCbCr(96, 152, 112) -> BGR(139, 99, 74) to nearest integer.
    good = sample((96, 152, 112))
    files = {"color": good, "gray": sample((64,)), "truncated": good[:-1]}
    for name, marker, offset, value in (
        ("huge", 0xc0, 5, 0xff), ("unknown", 0xc0, 1, 0xc3),
        ("quant", 0xdb, 5, 0), ("table", 0xc4, 5, 3), ("scan", 0xda, 5, 9),
    ):
        damaged = bytearray(good)
        damaged[good.index(bytes((255, marker))) + offset] = value
        files[name] = damaged
    for name, data in files.items():
        (folder / f"{name}.jpg").write_bytes(data)
    return folder


def tables(data):
    while data:
        kind, counts = data[0], data[1:17]
        data = data[17:]
        symbols = {}
        code = 0
        for width, n in enumerate(counts, 1):
            for value in data[:n]:
                symbols[format(code, f"0{width}b")] = value
                code += 1
            data = data[n:]
            code *= 2
        yield kind, symbols


def check(value, reason):
    if not value:
        raise SystemExit(reason)


def result(data):
    check(data[:2] == b"\xff\xd8" and data[-2:] == b"\xff\xd9", "JPEG boundaries")
    pos = 2
    sampling, lookup, tables_present = {}, {}, set()
    while pos < len(data) - 2:
        prefix, marker, length = struct.unpack_from(">BBH", data, pos)
        check(prefix == 255 and length >= 2, "JPEG segment length")
        payload = data[pos + 4:pos + 2 + length]
        pos += length + 2
        if marker == 0xdb:
            for i in range(0, len(payload), 65):
                check(len(payload[i + 1:i + 65]) == 64 and all(payload[i + 1:i + 65]), "DQT")
                tables_present.add(payload[i])
        if marker == 0xc4:
            lookup.update(tables(payload))
        if marker == 0xc0:
            check(struct.unpack_from(">BHHB", payload) == (8, 16, 16, 3), "JPEG 8-bit three-channel frame")
            for component, rate, quant in struct.iter_unpack("BBB", payload[6:]):
                sampling[component] = (rate >> 4, rate & 15, quant)
        if marker != 0xda:
            continue
        check(len(sampling) == 3 and payload[0] == 3 and payload[-3:] == b"\0\x3f\0", "JPEG scan")
        bitstream = "".join(f"{b:08b}" for b in data[pos:-2].replace(b"\xff\0", b"\xff"))
        bit = 0

        def symbol(table):
            nonlocal bit
            for width in range(1, 17):
                code = bitstream[bit:bit + width]
                if code in lookup[table]:
                    bit += width
                    return lookup[table][code]
            raise SystemExit("invalid JPEG entropy symbol")

        # Every 8x8 DCT of a uniform 128-sample block is zero after level
        # shifting. Verify the complete entropy stream without another codec.
        count_x = (2 + max(v[0] for v in sampling.values()) - 1) // max(v[0] for v in sampling.values())
        count_y = (2 + max(v[1] for v in sampling.values()) - 1) // max(v[1] for v in sampling.values())
        for _ in range(count_x * count_y):
            for component, selectors in struct.iter_unpack("BB", payload[1:-3]):
                h, v, quant = sampling[component]
                check(quant in tables_present and h and v, "JPEG component")
                for _ in range(h * v):
                    check(symbol(selectors >> 4) == 0, "expected DC difference zero")
                    check(symbol(16 | (selectors & 15)) == 0, "expected only AC end-of-block")
        check(bitstream[bit:] == "1" * (-bit % 8), "unexpected JPEG entropy tail")
        return
    raise SystemExit("missing baseline JPEG scan")


verify("wic_jpeg", result, setup=setup, callbacks=3)
