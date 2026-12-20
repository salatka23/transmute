"""Generate owned Win32 RT_ACCELERATOR resources and malformed table cases."""
from pathlib import Path
import struct
import sys


def resource(name, payload):
    kind = 9 if name else 0
    token = (struct.pack("<HH", 0xffff, name) if isinstance(name, int)
             else (name + "\0").encode("utf-16le"))
    fields = struct.pack("<HH", 0xffff, kind) + token
    fields += bytes(-len(fields) % 4)
    header = struct.pack("<II", len(payload), 24 + len(fields)) + fields
    header += struct.pack("<IHHII", 0, 0x30 if kind else 0, 0x409 if kind else 0, 0, 0)
    return header + payload + bytes(-len(payload) % 4)


def entry(flags, key, command):
    # Resource entries use four WORDs. ACCEL in application memory is six bytes.
    return struct.pack("<HHHH", flags, key, command, 0)


if __name__ == "__main__":
    assert sys.argv[1] == "--make-resource"
    keys = (entry(9, ord("S"), 501) + entry(13, ord("S"), 502) +
            entry(17, ord("X"), 503) + entry(0, ord("q"), 504) +
            entry(1, 0x70, 0xf060) + entry(0x85, 0x71, 777))
    contents = (resource(0, b"") + resource(51, keys) +
                resource("Editing", entry(0x81, ord("N"), 601)) +
                resource(52, keys[:-1]) + resource(53, keys[:8]) +
                resource(54, keys[-8:] + keys[-8:]))
    Path(sys.argv[2]).write_bytes(contents)
