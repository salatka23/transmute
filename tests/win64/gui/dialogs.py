"""Generate owned standard/extended RT_DIALOG records and two malformed cases."""
from pathlib import Path
import struct
import sys


def aligned(data):
    return data + bytes(-len(data) % 4)


def title(text):
    return (text + "\0").encode("utf-16le")


def dialog(extended):
    items = [
        (0x82, 101, "Name Ω", 0x50000000, 4, 6, 40, 12),
        (0x81, 102, "Initial", 0x50810000, 48, 6, 110, 12),
        (0x80, 103, "&Save", 0x50010001, 48, 24, 50, 16),
    ]
    if extended:
        data = struct.pack("<HHIIIHhhhh", 1, 0xffff, 0, 0, 0x80c00040, len(items), 10, 10, 170, 45)
    else:
        data = struct.pack("<IIHhhhh", 0x80c00040, 0, len(items), 10, 10, 170, 45)
    data += bytes(4) + title("Dialog Ω")
    data += (struct.pack("<HHBB", 9, 400, 0, 1) if extended else struct.pack("<H", 9)) + title("System")
    for cls, ident, text, style, x, y, w, h in items:
        data = aligned(data)
        if extended:
            data += struct.pack("<IIIhhhhI", 0, 0, style, x, y, w, h, ident)
        else:
            data += struct.pack("<IIhhhhH", style, 0, x, y, w, h, ident)
        data += struct.pack("<HH", 0xffff, cls) + title(text) + bytes(2)
    return data


def resource(index, payload):
    kind = 5 if index else 0
    return struct.pack("<IIHHHHIHHII", len(payload), 32, 0xffff, kind, 0xffff, index,
                       0, 0x30 if index else 0, 0x409 if index else 0, 0, 0) + aligned(payload)


if __name__ == "__main__":
    assert sys.argv[1] == "--make-resource"
    Path(sys.argv[2]).write_bytes(resource(0, b"") + resource(7, dialog(False)) +
                                  resource(8, dialog(True)) + resource(9, dialog(False)[:-1]) +
                                  resource(10, dialog(True)[:31]))
