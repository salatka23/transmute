"""Wrap our linked AMD64 editor in a Win32 binary RCDATA resource."""
from pathlib import Path
import struct
import sys


def resource(kind, name, data):
    return struct.pack("<II4HIHHII", len(data), 32, 65535, kind, 65535, name,
                       0, 0x30 if data else 0, 1033 if data else 0, 0, 0) + data + bytes(-len(data) % 4)


payload, output = map(Path, sys.argv[1:])
output.write_bytes(resource(0, 0, b"") + resource(10, 101, payload.read_bytes()))
