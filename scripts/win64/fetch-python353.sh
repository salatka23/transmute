#!/bin/sh
# Optional end-of-life CPython used only for the isolated Win64 compatibility
# tests. The library is the open-source Python build distributed with Blender
# 2.79b. Verify its exact ZIP directory and member ranges, compressed stream,
# CRC32 and final DLL. Verification covers those ranges only. The rest of the
# archive is never downloaded. The matching PSF source is verified as a whole.
set -eu
cd "$(dirname "$0")/../.."
exec python3 -I - "$@" <<'PY'
import argparse
import hashlib
import os
from pathlib import Path
import struct
import tempfile
import urllib.request
import zlib

parser = argparse.ArgumentParser(description="Fetch only pinned open-source CPython test inputs.")
parser.add_argument("--check-remote", action="store_true", help="recheck all public byte ranges even if cached")
args = parser.parse_args()
blender = "https://download.blender.org/release/Blender2.79/blender-2.79b-windows64.zip"
psf = "https://www.python.org/ftp/python/3.5.3/Python-3.5.3.tar.xz"
member_name = b"blender-2.79b-windows64/python35.dll"
zip_size = 115536799
dll_size = 3930112
dll_digest = "002e2e1cdbaea3d0ad416bfa95fd70f3ea51597c1ac963fc2c82e0cf011a205e"
source_size = 15213396
source_digest = "eefe2ad6575855423ab630f5b51a8ef6e5556f774584c06beab4926f930ddbb0"


def require(condition, reason):
    if not condition:
        raise SystemExit(reason)


def verify(data, size, digest):
    require(len(data) == size and hashlib.sha256(data).hexdigest() == digest,
            f"unexpected length or SHA-256, expected {size} bytes and {digest}")
    return data


class ExactOrigin(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args):
        raise SystemExit("unexpected download redirect")


opener = urllib.request.build_opener(ExactOrigin())


def fetch(url, size, digest, start=None):
    headers = {"Accept-Encoding": "identity"}
    if start is not None:
        requested = f"{start}-{start+size-1}"
        headers["Range"] = "bytes=" + requested
    with opener.open(urllib.request.Request(url, headers=headers), timeout=60) as response:
        require(response.status == (206 if start is not None else 200), "unexpected HTTP status")
        require(response.headers.get("Content-Encoding", "identity") == "identity", "unexpected HTTP encoding")
        if start is not None:
            require(response.headers.get("Content-Range") == f"bytes {requested}/{zip_size}", "wrong ZIP range")
        length = response.headers.get("Content-Length")
        require(length is None or length == str(size), "wrong HTTP length")
        return verify(response.read(size+1), size, digest)


def python_dll():
    # The pinned central directory includes the 22-byte end record.
    directory = fetch(blender, 608658, "d66fa8cd35a697c95800e8a21426bc179c5a59ece10b5d8d2ad7c0a3fefbfbc3",
                      start=114928141)
    end = struct.unpack("<4sHHHHIIH", directory[-22:])
    require(end == (b"PK\x05\x06", 0, 0, 4052, 4052, 608636, 114928141, 0), "unexpected ZIP layout")
    offset, entries = 0, []
    for _ in range(end[4]):
        row = struct.unpack_from("<4sHHHHHHIIIHHHHHII", directory, offset)
        require(row[0] == b"PK\x01\x02", "invalid central directory")
        name = directory[offset+46:offset+46+row[10]]
        if name == member_name:
            entries.append((row[3], row[4], row[7], row[8], row[9], row[-1]))
        offset += 46 + sum(row[10:13])
    require(offset == end[5] and entries == [(8, 8, 4143666251, 1638617, dll_size, 112599959)],
            "unexpected CPython entry")
    flags, method, crc, packed, size, start = entries[0]
    member = fetch(blender, 1638731, "8564e00fa35bf8146daeb022dc28832b3c62773a301edd139f712d809d5d625d",
                   start=start)
    header = struct.unpack_from("<4sHHHHHIIIHH", member)
    require(header[:4] == (b"PK\x03\x04", 20, flags, method) and header[6:9] == (0, 0, size)
            and member[30:30+header[9]] == member_name, "invalid local header")
    require(struct.unpack("<4sIII", member[-16:]) == (b"PK\x07\x08", crc, packed, size),
            "invalid data descriptor")
    data = verify(member[30+sum(header[9:]): -16], packed,
                  "9294d5e7e966ed5fd22cea479d0c0c9d77f6899c7fe8f71316301fda660c133d")
    decoder = zlib.decompressobj(-15)
    payload = decoder.decompress(data, size+1)
    require(decoder.eof and not decoder.unused_data and not decoder.unconsumed_tail
            and zlib.crc32(payload) == crc, "bad CPython DEFLATE stream")
    return verify(payload, dll_size, dll_digest)


def install(relative, size, digest, download):
    path = Path("artifacts/win64") / relative
    for part in reversed(path.parents):
        require(not part.is_symlink(), f"refusing symbolic link {part}")
        part.mkdir(exist_ok=True)
    require(not path.is_symlink(), f"refusing symbolic link {path}")
    if path.exists():
        require(path.is_file() and path.stat().st_size == size, f"invalid local input {path}")
        verify(path.read_bytes(), size, digest)
        if args.check_remote:
            download()
    else:
        data = download()
        with tempfile.NamedTemporaryFile(dir=path.parent) as staged:
            staged.write(data)
            staged.flush()
            os.link(staged.name, path)
    print(f"{digest}  {path}")


install("blender279/python35.dll", dll_size, dll_digest, python_dll)
install("python353/Python-3.5.3.tar.xz", source_size, source_digest,
        lambda: fetch(psf, source_size, source_digest))
PY
