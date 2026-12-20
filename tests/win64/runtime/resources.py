"""Generate owned .res inputs, then test a linked PE32+ and damaged copies."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


def padded(data):
    return data + bytes(-len(data) % 4)


def identifier(value):
    if isinstance(value, int):
        return struct.pack("<HH", 0xFFFF, value)
    return (value + "\0").encode("utf-16le")


def record(kind, name, lang, data):
    ids = padded(identifier(kind) + identifier(name))
    attrs = struct.pack("<IHHII", 0, 0x30 if data else 0, lang, 0, 0)
    return struct.pack("<II", len(data), 24 + len(ids)) + ids + attrs + padded(data)


def strings(values):
    result = bytearray()
    for i in range(16):
        data = values.get(i, "").encode("utf-16le")
        result.extend(struct.pack("<H", len(data) // 2) + data)
    return bytes(result)


def make_resource(target):
    a = strings({0: "first", 1: "Hi\0Ω🚀", 2: "next", 15: "last"})
    b = strings({0: "bloc2"})
    target.write_bytes(b"".join([
        record(0, 0, 0, b""), record(10, 42, 0x0409, b"english"),
        record(10, 42, 0x040C, b"francais"), record(10, 43, 0, b"neutral"),
        record("CUSTOM", "DATA Ω", 0x0409, b"named\0data"),
        record(6, 3, 0x409, a), record(6, 4, 0x409, b),
    ]))


def damaged(image):
    # Read LLD's section table and offsets independently of the runtime.
    def u32(at):
        return struct.unpack_from("<I", image, at)[0]

    def u16(at):
        return struct.unpack_from("<H", image, at)[0]

    nt = u32(60)
    start = nt + 24 + u16(nt + 20)
    section = next(i for i in range(start, start + 40 * u16(nt + 6), 40)
                   if image[i:i + 8].rstrip(b"\0") == b".rsrc")
    root = u32(section + 20)
    rva = u32(section + 12)

    def entry(table, key):
        first = table + 16
        end = first + 8 * (u16(table + 12) + u16(table + 14))
        return next(i for i in range(first, end, 8) if u32(i) == key)

    def subdir(at):
        return root + (u32(at + 4) & 0x7FFFFFFF)

    raw = entry(root, 10)
    name = entry(subdir(raw), 42)
    lang = entry(subdir(name), 0x0409)
    data = subdir(lang)
    string_table = image.index(strings({0: "first", 1: "Hi\0Ω🚀", 2: "next", 15: "last"}))
    assert u32(data) == rva + image.index(b"english", root) - root

    def change(at, value, fmt="<I"):
        out = bytearray(image)
        struct.pack_into(fmt, out, at, value)
        return out

    yield "table-size", 1, change(root + 14, 65535, "<H")
    yield "cycle", 1, change(raw + 4, 0x80000000)
    yield "subdirectory", 1, change(name + 4, 0xFFFFFFF0)
    yield "early-leaf", 1, change(name + 4, data - root)
    yield "late-table", 1, change(lang + 4, 0x80000000)
    yield "bad-rva", 1, change(data, 0xFFFFFFF0)
    yield "bad-size", 1, change(data + 4, 0xFFFFFFFF)
    yield "payload-in-table", 1, change(data, rva)
    yield "payload-in-descriptor", 1, change(data, rva + data - root)
    yield "reserved", 1, change(data + 12, 1)
    yield "string-count", 2, change(string_table + 12, 0xFFFF, "<H")
    yield "name-offset", 3, change(root + 16, 0xFFFFFFF0)


def test(runner, fixture, scratch, readobj, linker=None):
    report = subprocess.check_output([readobj, "--coff-resources", fixture], text=True, timeout=10)
    assert "CUSTOM" in report and "STRINGTABLE" in report and "RCDATA" in report, report
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        base = Path(root)
        prefix = base / "prefix"
        prefix.mkdir()
        # A second, real resource-only DLL with colliding IDs is loaded and
        # unloaded by the EXE. Keep both PEs in the disposable test directory.
        source = base / "words.res"
        source.write_bytes(record(0, 0, 0, b"") + record(10, 42, 0x409, b"dll") +
                           record(6, 3, 0x409, strings({1: "DLL"})))
        linker = linker or readobj.with_name("lld-link")
        subprocess.run([linker, "/nologo", "/machine:x64", "/dll", "/noentry", "/nodefaultlib",
                        "/timestamp:0", "/base:0x180000000", f"/out:{base / 'words.dll'}", source],
                       check=True, timeout=10)
        owned = base / fixture.name
        owned.write_bytes(fixture.read_bytes())
        programs = [(owned, 0)]
        for label, arg, data in damaged(fixture.read_bytes()):
            path = base / (label + ".exe")
            path.write_bytes(data)
            programs.append((path, arg))
        for mode in ("interp", "jit"):
            start = time.perf_counter()
            instructions = 0
            for image, arg in programs:
                run = subprocess.run([runner, "--engine", mode, "--prefix", prefix,
                                      "--stats", "--arg", str(arg), image],
                                     capture_output=True, timeout=10)
                expected = (b"malformed resource rejected\n" if arg else
                            b"resources type/name/language, UTF-16 and pointer OK\n")
                assert run.returncode == 0 and run.stdout == expected, (image, run)
                stats = json.loads(run.stderr)
                assert stats["exit_code"] == 0 and stats["fallback"] == 0, stats
                if mode == "jit":
                    assert stats["jit_instructions"] and not stats["interpreted"], stats
                    instructions += stats["jit_instructions"]
                else:
                    assert stats["interpreted"] and not stats["jit_instructions"], stats
                    instructions += stats["interpreted"]
            elapsed = time.perf_counter() - start
            print(f"{mode} resources images={len(programs)} instructions={instructions} "
                  f"fallback=0 wall_ms={1000 * elapsed:.2f}")


if __name__ == "__main__":
    if sys.argv[1] == "--make-resource":
        make_resource(Path(sys.argv[2]))
    else:
        test(*map(Path, sys.argv[1:]))
