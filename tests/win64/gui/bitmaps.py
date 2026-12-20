"""Generate an original two-image palette strip and malformed RT_BITMAPs."""
from pathlib import Path
import struct
import sys


def resource(index, payload):
    kind = 2 if index else 0
    prefix = struct.pack("<IIHHHHIHHII", len(payload), 32, 0xffff, kind, 0xffff, index,
                         0, 0x30 if index else 0, 0x409 if index else 0, 0, 0)
    return prefix + payload + bytes(-len(payload) % 4)


def strip(width=4):
    # BITMAPINFOHEADER, four RGBQUADs, then bottom-to-top DWORD-aligned rows.
    info = struct.pack("<IiiHHIIiiII", 40, width, 2, 1, 8, 0, 8, 0, 0, 4, 0)
    palette = struct.pack("<IIII", 0xff00ff, 0xff0000, 0x00ff00, 0x0000ff)
    return info + palette + bytes([2, 3, 0, 1, 0, 1, 3, 2])


if __name__ == "__main__":
    assert sys.argv[1] == "--make-resource"
    Path(sys.argv[2]).write_bytes(resource(0, b"") + resource(5, strip()) +
                                  resource(6, strip()[:-1]) + resource(7, strip(0x7fffffff)))
