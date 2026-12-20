"""Produce two owned Win32 RT_MENU templates and one malformed menu."""
from pathlib import Path
import struct
import sys


def aligned(data):
    return data + bytes(-len(data) % 4)


def title(text):
    return (text + "\0").encode("utf-16le")


def classic():
    return b"".join([
        struct.pack("<HHH", 0, 0, 0x10), title("&File"),
        struct.pack("<HH", 0, 101), title("&Save"),
        struct.pack("<HH", 0x80, 102), title("E&xit"),
        struct.pack("<HH", 0x80, 103), title("&Help"),
    ])


def extended():
    return b"".join([
        struct.pack("<HHI", 1, 4, 0),
        aligned(struct.pack("<IIIH", 0, 0, 901, 0x81) + title("View")),
        struct.pack("<I", 0),
        aligned(struct.pack("<IIIH", 0, 8, 902, 0x80) + title("Zoom Ω")),
    ])


def resource(kind, index, payload):
    prefix = struct.pack("<IIHHHHIHHII", len(payload), 32, 0xffff, kind, 0xffff, index,
                         0, 0x30 if payload else 0, 0x409 if payload else 0, 0, 0)
    return prefix + aligned(payload)


if __name__ == "__main__":
    assert sys.argv[1] == "--make-resource"
    Path(sys.argv[2]).write_bytes(resource(0, 0, b"") + resource(4, 7, classic()) +
                                  resource(4, 8, extended()) + resource(4, 9, classic()[:-2]))
