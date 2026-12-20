#!/usr/bin/env python3
"""Build original ECMA-335 assemblies without a .NET SDK, runtime or library image."""

import argparse
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile


def pack(fmt, *args):
    return struct.pack("<" + fmt, *args)


def align(buf):
    return buf + bytes(-len(buf) % 4)


def compressed(n):
    if n < 128:
        return bytes([n])
    if n < 0x4000:
        return (n | 0x8000).to_bytes(2, "big")
    return (n | 0xc0000000).to_bytes(4, "big")


class IL:
    """Small assembler with forward/backward branch fixups in CIL byte offsets."""
    def __init__(self):
        self.body = bytearray()
        self.labels = {}
        self.branches = {}

    def emit(self, *ops):
        self.body.extend(ops)

    def token(self, op, token):
        self.body += pack("BI", op, token)

    def branch(self, op, label):
        self.branches[len(self.body) + 1] = label
        self.token(op, 0)

    def label(self, name):
        assert name not in self.labels
        self.labels[name] = len(self.body)

    def finish(self, locals_token):
        for pos, label in self.branches.items():
            struct.pack_into("<i", self.body, pos, self.labels[label] - pos - 4)
        if not locals_token and len(self.body) < 64:
            return bytes([2 | len(self.body) << 2]) + self.body
        return pack("HHII", 0x3013, 8, len(self.body), locals_token) + self.body


class Assembly:
    """An owned metadata producer. Table schemas are ECMA-335 II.22–25."""
    def __init__(self):
        self.tables = {}
        self.strings = bytearray(1)
        self.blobs = bytearray(1)
        self.users = bytearray(1)
        self.body = bytearray()
        self.methods = []
        self.entry = 0

        self.row(0, "HHHHH", 0, self.string("managed.exe"), 1, 0, 0)
        self.row(32, "IHHHHIHHH", 0, 1, 0, 0, 0, 0, 0, self.string("Managed"), 0)
        self.row(35, "HHHHIHHHH", 4, 0, 0, 0, 0, self.blob(bytes.fromhex("b77a5c561934e089")),
                 self.string("mscorlib"), 0, 0)
        self.object_type = self.system("Object")
        self.row(2, "IHHHHH", 0, self.string("<Module>"), 0, 0, 1, 1)
        self.row(2, "IHHHHH", 0x100101, self.string("Program"), 0, (self.object_type << 2) | 1, 1, 1)

    def row(self, table, fmt, *values):
        rows = self.tables.setdefault(table, [])
        rows.append(pack(fmt, *values))
        return len(rows)

    def string(self, value):
        pos = len(self.strings)
        self.strings += value.encode("utf-8") + b"\0"
        return pos

    def blob(self, data):
        pos = len(self.blobs)
        self.blobs += compressed(len(data)) + bytes(data)
        return pos

    def user(self, text):
        pos = len(self.users)
        data = text.encode("utf-16-le")
        special = any(ord(c) > 126 or c in "'-" or ord(c) in (*range(1,9), *range(14,32)) for c in text)
        self.users += compressed(len(data) + 1) + data + bytes([special])
        return 0x70000000 | pos

    def system(self, name):
        return self.row(1, "HHH", 6, self.string(name), self.string("System"))

    def member(self, owner, name, signature):
        return 0x0a000000 | self.row(10, "HHH", (owner << 3) | 1, self.string(name), self.blob(signature))

    def field(self, name, signature, shared=False):
        flags = 6 | (0x10 if shared else 0)
        return 0x04000000 | self.row(4, "HHH", flags, self.string(name), self.blob([6, *signature]))

    def method(self, name, signature, locals_sig=None, native=None):
        token = 0x06000001 + len(self.methods)
        local = 0
        body = IL()
        if locals_sig:
            local = 0x11000000 | self.row(17, "H", self.blob(locals_sig))
        if native:
            module = self.row(26, "H", self.string(native[0]))
            self.row(28, "HHHH", 0x101, ((token & 0xffffff) << 1) | 1, self.string(native[1]), module)
        flags = 0x86 if signature[0] & 0x20 else 0x96
        if name in (".ctor", ".cctor"):
            flags |= 0x1800
        self.methods.append((self.string(name), self.blob(signature), local, native, body, flags))
        return token, body

    def image(self, rva):
        body = bytearray(72)
        self.tables[6] = []
        for name, signature, local, native, method, flags in self.methods:
            pos = len(body) + rva
            if not native:
                body += align(method.finish(local))
            self.row(6, "IHHHHH", 0 if native else pos, 0x80 if native else 0,
                     flags | (0x2000 if native else 0), name, signature, 1)
        ids = sorted(self.tables)
        valid = sum(1 << i for i in ids)
        tables = pack("IBBBBQQ", 0, 2, 0, 0, 1, valid, valid & (1 << 28))
        tables += b"".join(pack("I", len(self.tables[i])) for i in ids)
        tables += b"".join(b"".join(self.tables[i]) for i in ids)
        guid = bytes.fromhex("d2c2d9600a4b2b4d88bcb313447472b1")
        streams = [("#~", align(tables)), ("#Strings", align(self.strings)),
                   ("#US", align(self.users)), ("#GUID", guid), ("#Blob", align(self.blobs))]
        version = align(b"v4.0.30319\0")
        root = pack("IHHII", 0x424a5342, 1, 1, 0, len(version)) + version + pack("HH", 0, len(streams))
        offset = len(root) + sum(8 + len(align(name.encode() + b"\0")) for name, _ in streams)
        for name, contents in streams:
            root += pack("II", offset, len(contents)) + align(name.encode() + b"\0")
            offset += len(contents)
        metadata = root + b"".join(contents for _, contents in streams)
        body[:24] = pack("IHHIIII", 72, 2, 5, rva + len(body), len(metadata), 1, self.entry)
        return body + metadata


def build(args):
    src = Path(__file__).resolve().parents[3] / "tests/win64/managed"
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    assembly = Assembly()
    runpy.run_path(str(src / "program.py"))["emit"](assembly)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        def run(*cmd):
            subprocess.run(cmd, check=True, cwd=tmp)
        (Path(tmp) / "payload.bin").write_bytes(assembly.image(0))
        target = "--target=x86_64-pc-windows-msvc"
        common = ["/nologo", "/machine:x64", "/nodefaultlib", "/timestamp:0"]
        run(args.dlltool, "-m", "i386:x86-64", "-d", src / "mscoree.def", "-l", "mscoree.lib")
        run(args.clang, target, "-c", src / "entry.s", "-o", "entry.obj")
        run(args.lld_link, *common, "/entry:entry", "/subsystem:console", "/out:stub.exe",
            "entry.obj", "mscoree.lib")
        run(args.clang, target, "-c", "-O2", "-fno-stack-protector", "-ffreestanding", "-nostdinc",
            src / "bridge.c", "-o", "bridge.obj")
        run(args.lld_link, *common, "/dll", "/noentry", "/out:bridge.dll", "bridge.obj")
        (out / "bridge.dll").write_bytes((Path(tmp) / "bridge.dll").read_bytes())
        image = bytearray((Path(tmp) / "stub.exe").read_bytes())
    nt, = struct.unpack_from("<I", image, 0x3c)
    count, = struct.unpack_from("<H", image, nt + 6)
    size, = struct.unpack_from("<H", image, nt + 20)
    opt = nt + 24
    for i in range(count):
        off = opt + size + 40*i
        name, length, rva, _, raw = struct.unpack_from("<8sIIII", image, off)
        if name.rstrip(b"\0") == b".clr":
            payload = assembly.image(rva)
            assert len(payload) == length
            image[raw:raw+length] = payload
            struct.pack_into("<II", image, opt + 112 + 14*8, rva, 72)
            break
    else:
        raise RuntimeError("linked PE has no CLI payload")
    (out / "managed.exe").write_bytes(image)
    # A CLI-only PE32+ need not have an unmanaged entry point or imports.
    struct.pack_into("<I", image, opt + 16, 0)
    for index in (1, 12):
        struct.pack_into("<II", image, opt + 112 + index*8, 0, 0)
    (out / "managed-direct.exe").write_bytes(image)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("clang", "lld-link", "dlltool"):
        parser.add_argument("--" + name, required=True, type=lambda s: Path(s).absolute())
    parser.add_argument("--output", required=True, type=Path)
    build(parser.parse_args())
