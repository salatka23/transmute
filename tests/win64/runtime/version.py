"""Generate an owned VERSIONINFO and check version.dll using real linked PEs."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


def aligned(data):
    return data + bytes(-len(data) % 4)


def wide(text):
    return (text + "\0").encode("utf-16le")


def node(key, value=b"", children=(), text=True):
    size = len(value) // (2 if text else 1)
    data = aligned(struct.pack("<HHH", 0, size, int(text)) + wide(key)) + value
    for child in children:
        data = aligned(data) + child
    return struct.pack("<H", len(data)) + data[2:]


def version(major):
    fixed = struct.pack("<13I", 0xFEEF04BD, 0x10000, (major << 16) | 42, 0x110004,
                        0x7002A, 0x220005, 0x3F, 0, 0x40004, 1, 0, 0, 0)
    strings = node("040904B0", children=(
        node("FileDescription", wide("工具 🧪")),
        node("CompanyName", wide("Local test")),
    ))
    pair = node("Translation", struct.pack("<HH", 0x0409, 1200), text=False)
    return node("VS_VERSION_INFO", fixed, (
        node("StringFileInfo", children=(strings,)),
        node("VarFileInfo", children=(pair,)),
    ), text=False)


def record(data, kind, name, flags, language):
    # The 32-byte ordinal resource header consumed by lld-link.
    return struct.pack("<IIHHHHIHHII", len(data), 32, 0xFFFF, kind, 0xFFFF, name,
                       0, flags, language, 0, 0) + aligned(data)


if sys.argv[1] == "--make-resource":
    Path(sys.argv[2]).write_bytes(record(b"", 0, 0, 0, 0) + record(version(7), 16, 1, 0x30, 0x0409))
    sys.exit(0)


def patched(data, at, fmt, value):
    out = bytearray(data)
    struct.pack_into(fmt, out, at, value)
    return out


def resource_offset(image):
    nt, = struct.unpack_from("<I", image, 60)
    count, = struct.unpack_from("<H", image, nt + 6)
    size, = struct.unpack_from("<H", image, nt + 20)
    for i in range(count):
        section = nt + 24 + size + 40 * i
        if image[section:section + 8].rstrip(b"\0") == b".rsrc":
            return struct.unpack_from("<I", image, section + 20)[0]
    raise ValueError("linked PE has no resource section")


runner, fixture, scratch, readobj = map(Path, sys.argv[1:])
report = subprocess.check_output([readobj, "--coff-resources", fixture], text=True, timeout=10)
assert "VERSIONINFO" in report and f"DataSize: {len(version(7))}" in report, report
image = fixture.read_bytes()
offset = image.index(version(7))
root = resource_offset(image)
assert struct.unpack_from("<I", image, root + 16) == (16,)
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root_dir:
        base = Path(root_dir)
        prefix = base / "drive"
        (prefix / "工具").mkdir(parents=True)
        (prefix / "工具" / "copy.exe").write_bytes(image.replace(version(7), version(9)))
        (prefix / "truncated.exe").write_bytes(image[:256])
        (prefix / "size.exe").write_bytes(patched(image, offset, "<H", 65535))
        (prefix / "bad.exe").write_bytes(patched(image, offset + 40, "<I", 0))
        (prefix / "none.exe").write_bytes(patched(image, root + 16, "<I", 14))
        (prefix / "loop.exe").write_bytes(patched(image, root + 20, "<I", 0x80000000))
        (prefix / "bounds.exe").write_bytes(patched(image, root + 20, "<I", 0xFFFFFFF0))
        (base / "outside.exe").write_bytes(image)
        (prefix / "link.exe").symlink_to(base.resolve() / "outside.exe")
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", mode, "--prefix", prefix, "--stats", fixture],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=10,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0 and run.stdout == b"version 7.42.17.4 and 9.42.17.4, UTF-16 and UTF-8\n", run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["services"] >= 20, stats
        if mode == "jit":
            assert stats["host"] == "arm64" and stats["jit_instructions"] and not stats["fallback"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        print(f"{mode} version wall_ms={1000 * elapsed:.2f}", run.stdout.decode().strip())
