"""Known answers for stream_paths.c under both guest engines and CRTs.

The public Microsoft Learn contracts for _access, _chmod, _rmdir, _sopen_s,
fopen_s, fgetpos and fsetpos supply the API results. The guest drive uses
UTF-8 narrow paths, UTF-16LE wide paths and Win32 errors. No native CRT is
loaded. Byte strings below also check sharing failures before truncation.
"""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


UNCHANGED = 63, 0x456789ab
RECORD = struct.Struct("<qiIq")
KERNEL = {
    "GetStdHandle", "WriteFile", "ReadFile", "CreateFileW", "CloseHandle",
    "GetLastError", "GetCurrentDirectoryW", "GetModuleHandleW", "GetProcAddress", "ExitProcess",
}
SEED = b"unchanged\x00\xff"
DIRECTORY = "Lab/猫🌍"


def reference():
    cases = []

    def row(label, result=0, detail=0, error=UNCHANGED[0], dos=UNCHANGED[1]):
        cases.append((label, RECORD.pack(result, error, dos, detail)))

    def fail(label, error, dos=UNCHANGED[1], *, result=-1, detail=0):
        row(label, result, detail, error, dos)

    # Local validation errors preserve the previous OS error. Failed guest
    # filesystem operations expose the pre-translation Win32 error as well.
    cwd = ("C:\\" + DIRECTORY.replace("/", "\\")).encode("utf-16le")
    row("set doserrno", dos=0xfedcba98)
    row("get doserrno", detail=0xfedcba98, dos=0xfedcba98)
    row("null doserrno output", 22) # reported by the result alone
    row("mkdir")
    fail("case-insensitive duplicate directory", 17, 183)
    row("chdir")
    row("Unicode mkdir")
    row("Unicode chdir")
    fail("failed chdir", 2, 3)
    fail("current directory", 41, 145)
    fail("root directory", 41, 145)
    row("Win32 cwd units", len(cwd)//2)
    fail("missing mkdir parent", 2, 3)
    fail("missing leaf", 2, 2)
    fail("secure missing leaf", 2, 2, result=2)
    fail("secure missing parent", 2, 3, result=2)
    fail("invalid access bit", 22)
    fail("invalid secure access bit", 22, result=22)
    fail("null access path", 22, result=22)
    fail("null chdir", 22)
    row("directory read-only attribute")
    row("directory always accessible")
    row("restore directory")
    row("UTF-8 directory")
    fail("unmapped drive", 2, 15)
    row("above the root directory")
    fail("reserved metadata", 13, 5)
    fail("access through link", 13, 5)
    fail("chmod through link", 13, 5)
    fail("malformed UTF-8", 42, 1113, result=42)
    fail("malformed UTF-16", 42, 1113, result=42)
    row("temporary mkdir")
    row("case-insensitive rmdir")
    fail("missing rmdir", 2, 3)

    fail("fopen_s missing", 2, 2, result=2)
    fail("wfopen_s through link", 13, 5, result=13)
    for label in ("null filename", "null mode", "mixed text/binary", "null FILE output"):
        fail(label, 22, result=22)
    fail("bad FILE share flag", 22, result=0)
    fail("empty filename", 22, result=0)
    fail("sopen_s missing", 2, 2, result=2, detail=-1)
    for label in ("bad share", "bad permissions", "read-only truncation", "null sopen_s path"):
        fail(label, 22, result=22, detail=-1)
    fail("null fd output", 22, result=22)
    fail("bad access flags", 22)
    fail("bad wide share", 22)

    payload = b"abc\0\xffZ"
    far = 2**32 + 5
    row("wide secure update", detail=1)
    fail("secure writer denies readers", 13, 32)
    row("buffered write", len(payload))
    row("unflushed fgetpos", detail=len(payload))
    row("logical vs raw cursor", len(payload), 0)
    row("fsetpos flush", detail=1)
    row("read ahead", payload[1], len(payload))
    row("pushback", ord("!"))
    row("logical pushback position", detail=1)
    row("restore undoes pushback")
    row("original byte", payload[1])
    row("short read sets EOF", len(payload[2:]), 1)
    row("position at EOF", detail=len(payload))
    row("fsetpos clears EOF")
    row("write after fsetpos", ord("?"))
    row("large seek")
    row("large fgetpos", detail=far)
    row("return to start")
    row("large fsetpos", detail=far)
    fail("negative seek preserves cursor", 22, 131, detail=far)
    for label in ("null get output", "null set input", "null get stream", "null set stream"):
        fail(label, 22)
    row("close update stream")
    fail("closed FILE", 9, 6, detail=far)
    fail("closed descriptor", 9, 6)
    row("closed kernel handle", detail=6)
    fail("exclusive create preserves bytes", 17, 80, result=17)
    row("secure append", detail=1)
    binary = payload + b"?++"
    row("buffered append position", detail=len(binary))
    row("close append")
    text = b"A\nB\n".replace(b"\n", b"\r\n")
    row("secure text", detail=1)
    row("split CRLF position", detail=text.index(b"B"))
    row("text byte", ord("B"))
    row("restore text position", detail=text.index(b"B"))
    row("restored text byte", ord("B"))
    fail("read-only stream error", 9, 6, detail=1)
    row("fsetpos preserves error", detail=1)
    row("close text")

    row("create read-only descriptor", detail=3)
    fail("duplicate retains denial", 13, 32, result=13, detail=-1)
    row("close last duplicate")
    row("read-only read")
    fail("read-only access", 13, 5, result=13)
    fail("read-only open", 13, 5)
    row("write implies read")
    row("read and write")
    row("chmod read-only")
    fail("wide read-only access", 13, 5, result=13)
    row("restore write")
    fail("descriptor exclusive create", 17, 80, result=17, detail=-1)
    row("deny writers", detail=3)
    fail("deny raw truncate", 13, 32)
    fail("deny stream truncate", 13, 32, result=0)
    row("deny Win32 truncate", -1, 32)
    fail("fdopen transfers ownership", 9, 6)
    fail("deny readers", 13, 32, result=0)
    row("allow second writer", detail=4)
    fail("Win32 denies truncation", 13, 32, result=13, detail=-1)
    fail("new share denies existing reader", 13, 32, result=0)
    fail("rmdir file", 41, 267)
    row("parent chdir")
    fail("non-empty rmdir", 41, 145)
    row("root chdir")
    row("final relative access")

    cases += [("UTF-8 cwd", cwd.decode("utf-16le").encode().ljust(32, b"\0")),
              ("UTF-16 cwd", cwd.ljust(64, b"\0")), ("kernel cwd", cwd.ljust(64, b"\0")),
              ("short read and untouched tail", payload[2:].ljust(8, b"\0"))]
    return cases, {"曲.bin": binary, "log-☃.txt": text, "shared.bin": b"lock!"}


def inspect(runner, image):
    proc = subprocess.run([runner, "--inspect-imports", image], stdin=subprocess.DEVNULL,
                          capture_output=True, check=True, timeout=10)
    info = json.loads(proc.stdout)
    if info["machine"] != "amd64" or info["dll"]:
        raise SystemExit("stream paths requires an AMD64 PE executable")
    crt = image.stem.removeprefix("stream_paths_")
    if crt not in ("msvcrt", "ucrtbase"):
        raise SystemExit(f"unexpected stream fixture name {image.name}")
    definition = Path(__file__).with_name(f"stream_paths_{crt}.def").read_text()
    expected = {(crt + ".dll", name, "service") for name in definition.split("EXPORTS")[1].split()}
    expected.update(("kernel32.dll", name, "service") for name in KERNEL)
    actual = {(imp["library"], imp["target"], imp["binding"]) for imp in info["imports"]}
    if expected != actual:
        raise SystemExit(f"{crt} unexpected imports {sorted(expected ^ actual)}")
    return crt


def compare(mode, data, cases):
    offset = 0
    for name, expected in cases:
        actual = data[offset:offset+len(expected)]
        if actual != expected:
            if len(actual) == len(expected) == RECORD.size:
                actual, expected = RECORD.unpack(actual), RECORD.unpack(expected)
            raise SystemExit(f"{mode} {name} at byte {offset} got {actual!r}, expected {expected!r}")
        offset += len(expected)
    if len(data) != offset:
        raise SystemExit(f"{mode} unexpected {len(data)-offset} trailing bytes")


def verify_files(root, files):
    # Even the negative symlink case has its target inside this disposable C:.
    link = root / "jump.bin"
    if not link.is_symlink() or os.readlink(link) != "seed.bin":
        raise SystemExit("guest changed the test link")
    base = root / DIRECTORY
    for parent, expected in ((root, {"Lab", "seed.bin", "jump.bin"}),
                             (root/"Lab", {"猫🌍"}), (base, set(files))):
        names = {p.name for p in parent.iterdir() if parent != root or p.name != ".transmute"}
        if names != expected or parent.is_symlink():
            raise SystemExit(f"unexpected drive contents {names ^ expected} in {parent.name}")
    for path, data in [(root/"seed.bin", SEED), *((base/name, data) for name, data in files.items())]:
        if path.is_symlink() or not path.is_file() or path.stat().st_size != len(data):
            raise SystemExit(f"unexpected file type or size for {path.name}")
        compare("drive", path.read_bytes(), [(path.name, data)])


def verify_stats(engine, stats, count):
    if (stats["host"] != "arm64" or stats["exit_code"] or stats["fallback"] or stats["exceptions"]
            or stats["workers"] or stats["appkit_events"] or stats["services"] < count
            or (stats["jit_blocks"] > 0) != (engine == "jit")
            or (stats["jit_instructions"] > 0) != (engine == "jit")
            or (stats["interpreted"] > 0) != (engine == "interp")):
        raise SystemExit(f"{engine} invalid execution counters {stats}")


def main():
    start = time.perf_counter()
    cases, files = reference()
    output = b"".join(payload for _, payload in cases)
    compare("reference", output, cases)
    print(f"stream paths reference {len(cases)} records, {len(output)} bytes, "
          f"{sum(map(len, files.values()))} file bytes, {1000*(time.perf_counter()-start):.3f} ms")
    if sys.argv[1:] == ["--reference-only"]:
        return
    if len(sys.argv) != 4:
        raise SystemExit("stream_paths.py RUNNER IMAGE SCRATCH | --reference-only")
    runner, image, scratch = (Path(arg).resolve() for arg in sys.argv[1:])
    crt = inspect(runner, image)
    for engine in ("jit", "interp"):
        with tempfile.TemporaryDirectory(prefix="stream-paths-", dir=scratch) as temporary:
            root = Path(temporary)
            (root/"seed.bin").write_bytes(SEED)
            (root/"jump.bin").symlink_to("seed.bin")
            start = time.perf_counter()
            proc = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", image],
                                  cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
            elapsed = (time.perf_counter()-start)*1000
            if proc.returncode:
                raise SystemExit(f"{crt} {engine} exit {proc.returncode}, stderr {proc.stderr[-1024:]!r}")
            stats = json.loads(proc.stderr)
            verify_stats(engine, stats, len(cases))
            compare(f"{crt} {engine}", proc.stdout, cases)
            verify_files(root, files)
            print(f"{crt} {engine} {len(cases)} records, {stats['services']} services, "
                  f"{stats['jit_instructions']} JIT / {stats['interpreted']} interpreted instructions, "
                  f"zero fallback, {elapsed:.2f} ms")


if __name__ == "__main__":
    main()
