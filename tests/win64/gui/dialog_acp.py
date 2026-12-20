"""Generate named and numeric RT_DIALOG resources, including a truncated item."""
from pathlib import Path
import struct
import sys


def aligned(data):
    return data + bytes(-len(data) % 4)


def wide(text):
    return (text + "\0").encode("utf-16le")


def dialog():
    items = [
        (0x82, 101, "&Name Ω", 0x50000000, 4, 6, 40, 12),
        (0x81, 102, "AΩ表", 0x50810000, 48, 6, 110, 12),
        (0x80, 103, "&Save", 0x50010001, 48, 24, 50, 16),
        (0x80, 2, "Cancel", 0x50010000, 104, 24, 50, 16),
    ]
    data = struct.pack("<IIHhhhh", 0x80c00000, 0, len(items), 10, 10, 170, 45)
    data += bytes(4) + wide("Dialog Ω")
    for cls, ident, text, style, x, y, w, h in items:
        data = aligned(data) + struct.pack("<IIhhhhH", style, 0, x, y, w, h, ident)
        data += struct.pack("<HH", 0xffff, cls) + wide(text) + bytes(2)
    return data


def resource(name, data):
    key = wide(name) if isinstance(name, str) else struct.pack("<HH", 0xffff, name)
    keys = aligned(struct.pack("<HH", 0xffff, 5 if name else 0) + key)
    header = struct.pack("<II", len(data), 24 + len(keys)) + keys
    header += struct.pack("<IHHII", 0, 0x30 if name else 0, 0x409 if name else 0, 0, 0)
    return header + aligned(data)


if __name__ == "__main__":
    assert sys.argv[1] == "--make-resource"
    payload = dialog()
    Path(sys.argv[2]).write_bytes(resource(0, b"") + resource("PANELΩ", payload) +
                                  resource(18, payload) + resource(19, payload[:-2]))
