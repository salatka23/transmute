"""Verify the runner's Darwin loader contract without assuming the build host's OS."""
from pathlib import Path
import struct
import subprocess
import sys

runner = Path(sys.argv[1])
target = tuple(int(v) for v in sys.argv[2].split("."))
assert 1 <= len(target) <= 3
target += (0,) * (3 - len(target))
image = runner.read_bytes()
magic, cpu, subtype, kind, commands, size, _, _ = struct.unpack_from("<8I", image)
assert (magic, cpu, subtype & 0xFFFFFF, kind) == (0xFEEDFACF, 0x100000C, 0, 2)
at = 32
versions = []
libraries = []
for _ in range(commands):
    tag, count = struct.unpack_from("<II", image, at)
    assert count >= 8 and at + count <= 32 + size
    if tag == 0x32:  # LC_BUILD_VERSION
        platform, packed = struct.unpack_from("<II", image, at + 8)
        assert platform == 1
        versions.append((packed >> 16, (packed >> 8) & 255, packed & 255))
    if tag in (0xC, 0x80000018, 0x8000001F, 0x80000023):  # load, weak, re-export, upward
        offset, = struct.unpack_from("<I", image, at + 8)
        name = image[at + offset:at + count].split(b"\0", 1)[0].decode()
        assert name.startswith(("/usr/lib/", "/System/Library/Frameworks/")), name
        libraries.append(name)
    at += count
assert at == size + 32 and libraries
assert versions == [target], (versions, target)
subprocess.run(["/usr/bin/codesign", "--verify", "--strict", runner], check=True)
print(f"Verified arm64, macOS {sys.argv[2]}, {len(libraries)} system dependencies and code signature")
