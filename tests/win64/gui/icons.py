"""Generate a small original Win32 icon and a truncated resource group."""
from pathlib import Path
import struct
import sys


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


def group():
    return struct.pack("<HHHBBBBHHIH", 0, 1, 1, 2, 2, 0, 0, 1, 32, len(icon()), 11)


if __name__ == "__main__":
    assert sys.argv[1] == "--make-resource"
    Path(sys.argv[2]).write_bytes(resource(0, b"") + resource(11, icon(), 3) +
                                  resource(100, group(), 14) + resource(101, group()[:-1], 14))
