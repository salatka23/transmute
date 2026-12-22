"""Independent Win64 formatted-input answers, with byte-level write guards.

The public Microsoft Learn scanf type/width and secure-input contracts supply
the conversion rules. Faults, size limits and rejected locale objects exercise
the emulator's checked guest-memory policy. No native scanf is used.
"""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


KERNEL = {"VirtualAlloc", "VirtualFree", "GetStdHandle", "WriteFile", "CreatePipe", "CloseHandle",
          "LoadLibraryW", "FreeLibrary", "GetProcAddress", "ExitProcess"}
FILES = {"narrow.txt": b" \t-012,0X2b%!\r\nabc-73 1.25e+2;xy\r\nZ",
         "utf8.txt": "猫é 17\r\nδ;8!".encode(),
         "wide.bin": "αβ,0xF=%\0!".encode("utf-16le")}
HEADER = struct.Struct("<iiii")
RECORD_BYTES = HEADER.size + 8*8
CRTS = ("msvcrt", "ucrtbase")


def integer(number, size=4):
    return (number % (1 << (size*8))).to_bytes(size, "little")


def wide(text):
    return text.encode("utf-16le")


def reference(crt):
    cases = []

    def row(label, result, *values, error=63, position=-1, flags=0):
        data = bytearray(b"\xa5" * RECORD_BYTES)
        HEADER.pack_into(data, 0, result, error, position, flags)
        if len(values) > 8:
            raise ValueError(label)
        for i, value in enumerate(values):
            raw = integer(value) if isinstance(value, int) else value
            if len(raw) > 8:
                raise ValueError(label)
            offset = HEADER.size+i*8
            data[offset:offset+len(raw)] = raw
        cases.append((label, bytes(data)))

    def fail(label, error=22):
        row(label, -1, error=error)

    nums = b" \t-128 +32767 -2147483648 -9223372036854775808 18446744073709551615"
    # msvcrt.dll has no hh size: the second h undoes the first.
    row("signed limits and LLP64", 5, integer(-128, 4 if crt == "msvcrt" else 1), integer(32767, 2), -(1 << 31),
        integer(-(1 << 63), 8), integer((1 << 64)-1, 8), len(nums))
    row("va_list integer bases", 8, -15, 63, 31, 15, 10, 255, -1, integer(0xabcd, 8))
    row("pointer and integer modifiers", 7, integer(0x1ffffffff, 8), b"x", 0xffffffff,
        integer(-77, 8), integer(88, 8), integer(-99, 8), integer(65535, 8))
    row("width, count and percent", 4, -12, integer(5, 4 if crt == "msvcrt" else 1), 34, 7, integer(10, 2), b"8", integer(13, 8))
    row("floating precisions", 6, struct.pack("<f", 1.25), struct.pack("<d", -250.0),
        struct.pack("<f", .5), struct.pack("<d", 6.0), struct.pack("<d", -0.0), 30, b"!")
    # Slightly above a binary32 midpoint. Rounding via binary64 would lose the final bit.
    row("direct binary32 and infinity", 3, 0x3f800001, integer(0x7ff0000000000000, 8), 0xff800000)
    row("width before exponent", 2, struct.pack("<d", 1.25), b"e-2", 8)
    row("partial mismatch", 1, 9)
    row("partial EOF", 1, 9)
    row("mismatch", 0)
    row("empty input", -1)
    row("only whitespace", -1)
    row("count on empty input", 0, 0)
    row("suppressed conversion", 0, 1)
    row("mismatched literal", 0)
    row("default locale", 2, -23, b"@")

    row("chars, string and scansets", 5, b" \t", b"xyz\0", b"12\0", b"hi\0", b"there\0", 18)
    row("bracket, dash, reversed range", 4, b"]--\0", b"ABc\0", b" hi\0", b"!")
    row("empty scanset match", 0)
    row("short exact character field", -1)
    row("short final field", 1, 9)
    row("secure suppression and sizes", 3, b"ABC\0", b"de", 89, 13)
    row("secure va_list", 4, b"a", b"bc\0", b"d\0", 89)
    row("short string buffer", 0, b"\0bc", error=34) # only the first element is cleared
    row("short character buffer", 1, 1, b"\0B", error=34)
    row("short scanset buffer", 0, b"\x00234", error=34)
    fail("zero character capacity")
    row("UTF-8 to UTF-16", 4, wide("猫\0"), wide("ç"), wide("é"), b"?", len("猫 ç é?".encode()))
    row("wide scanset and opposite size", 4, wide("雪Ω\0"), 42, b"!", b"hi\0", 11)
    row("wide secure units", 4, wide("🌍\0"), 42, wide("β"), b"!", 8)
    row("wide va_list", 3, "猫\0".encode(), wide("abc\0"), integer(99, 2))
    row("wide secure va_list", 3, wide("星"), b"+", "é\0".encode())
    row("wide capacity", 0, wide("\0犬"), error=34)
    row("wide default locale", 2, wide("ab\0"), wide("c"))
    fail("invalid multibyte input", 42)

    row("bounded last bytes", 1, 123, 3)
    row("width ends at page", 1, 123)
    fail("inaccessible numeric suffix", 14)
    fail("cross-page integer store", 14)
    fail("cross-page terminator", 14)
    row("fault after successful assignment", 1, 7, error=14)
    fail("split argument slot", 14)
    fail("wrapped argument slot", 14)
    fail("invalid format pointer", 14)
    fail("invalid source pointer", 14)
    if crt == "ucrtbase":
        row("common exact count at page", 1, 123, 3)
    row("bounded last wide units", 1, wide("96"), 2)
    fail("wide cross-page terminator", 14)
    for label in ("zero input count", "null source", "null format", "null output",
                  "incomplete percent", "unclosed scanset", "excessive width"):
        fail(label)
    row("explicit locale", 1, 1) # reads like the C locale

    row("buffered bases", 2, -10, 43, 12, position=12)
    row("file mismatch", 0, position=12)
    row("unread suffix", ord("!"), position=13)
    row("pushback", ord("#"), position=12)
    row("pushed character and CRLF", 3, b"#", b"abc\0", 73, 8, position=21)
    row("file va_list float", 1, struct.pack("<d", 125.0), 8, position=29)
    row("float delimiter", ord(";"), position=30)
    row("file va_list chars", 1, b"xy", 2, position=32)
    row("logical versus physical count", 2, b"\n", 1, b"Z", 2, position=35)
    row("file EOF", -1, position=35, flags=1)
    fail("closed FILE", 9)
    fail("null FILE")
    row("wide text", 2, wide("猫é\0"), 17, 5, position=8)
    row("wide text va_list", 2, wide("δ"), 8, 4, position=14)
    row("narrow after wide", ord("!"), position=15)
    row("wide binary", 2, wide("αβ\0"), 15, 6, position=12)
    row("wide binary NUL", 2, wide("\0"), wide("!"), 4, position=20)
    row("wide binary EOF", -1, position=20, flags=1)
    row("pipe prefix", 1, -21, 4)
    row("pipe suffix", 3, b"abc\0", 42, b"!", 8)
    row("pipe EOF", -1)

    if crt == "ucrtbase":
        row("common bounded", 2, 42, 12, 5)
        row("common secure", 3, 7, b"Word\0", b"!", 7)
        row("common secure short", 0, b"\0bc", error=34)
        row("common embedded NUL", 1, 1)
        row("common ISO wide strings", 2, "π\0".encode(), wide("🐱\0"), 4)
        row("common Windows wide strings", 2, wide("雪\0"), b"xy\0", 4)
        fail("unknown common options")
        fail("common explicit locale, null va_list", 14)
        row("common no argument used", 0)
        fail("null common stream")
        row("common narrow file", 4, -10, 43, b"!", b"abc\0", 17, position=18)
        row("common narrow delimiter", ord("-"), position=19)
        row("common wide file", 2, wide("αβ\0"), 15, 6, position=12)
        row("common wide delimiter", ord("="), position=13)
    return cases


def inspect(runner, image, crt):
    proc = subprocess.run([runner, "--inspect-imports", image], stdin=subprocess.DEVNULL,
                          capture_output=True, check=True, timeout=10)
    info = json.loads(proc.stdout)
    if info["machine"] != "amd64" or info["dll"]:
        raise SystemExit("scan_input requires an AMD64 executable")
    definition = Path(__file__).with_name(f"scan_input_{crt}.def").read_text()
    expected = {(crt + ".dll", name, "service") for name in definition.split("EXPORTS")[1].split()}
    expected.update(("kernel32.dll", name, "service") for name in KERNEL)
    actual = {(imp["library"], imp["target"], imp["binding"]) for imp in info["imports"]}
    if expected != actual:
        raise SystemExit(f"{crt} unexpected imports {sorted(expected ^ actual)}")


def compare(mode, data, cases):
    if len(data) != RECORD_BYTES * len(cases):
        raise SystemExit(f"{mode} got {len(data)} bytes, expected {RECORD_BYTES * len(cases)}")
    for i, (label, expected) in enumerate(cases):
        actual = data[i*RECORD_BYTES:(i+1)*RECORD_BYTES]
        if actual != expected:
            def show(record):
                return HEADER.unpack_from(record), record[HEADER.size:].hex(" ", 8)
            raise SystemExit(f"{mode} record {i} {label} got {show(actual)}, expected {show(expected)}")


def run(runner, image, scratch, crt, engine, cases):
    with tempfile.TemporaryDirectory(prefix="scan-input-", dir=scratch) as temporary:
        root = Path(temporary)
        for name, data in FILES.items():
            (root/name).write_bytes(data)
        start = time.perf_counter()
        proc = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", image],
                              cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
        elapsed = (time.perf_counter()-start)*1000
        if proc.returncode:
            raise SystemExit(f"{crt} {engine} exit {proc.returncode}, stderr {proc.stderr[-1024:]!r}")
        stats = json.loads(proc.stderr)
        if (stats["host"] != "arm64" or stats["exit_code"] or stats["fallback"] or stats["exceptions"]
                or stats["workers"] or stats["appkit_events"] or stats["services"] < len(cases)
                or (stats["jit_blocks"] > 0) != (engine == "jit")
                or (stats["jit_instructions"] > 0) != (engine == "jit")
                or (stats["interpreted"] > 0) != (engine == "interp")):
            raise SystemExit(f"{engine} invalid execution counters {stats}")
        compare(f"{crt} {engine}", proc.stdout, cases)
        for name, data in FILES.items():
            if (root/name).is_symlink() or (root/name).read_bytes() != data:
                raise SystemExit(f"{crt} {engine} modified {name}")
        print(f"{crt} {engine} {len(cases)} records, {len(proc.stdout)} bytes, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT / {stats['interpreted']} interpreted, zero fallback, {elapsed:.2f} ms")


def main():
    if sys.argv[1:] == ["--reference-only"]:
        for crt in CRTS:
            start = time.perf_counter()
            cases = reference(crt)
            data = b"".join(record for _, record in cases)
            compare(crt, data, cases)
            print(f"{crt} reference {len(cases)} records, {len(data)} bytes, {sum(map(len, FILES.values()))} "
                  f"file bytes, {1000*(time.perf_counter()-start):.3f} ms")
        return
    if len(sys.argv) != 4:
        raise SystemExit("scan_input.py RUNNER IMAGE SCRATCH | --reference-only")
    runner, image, scratch = (Path(arg).resolve() for arg in sys.argv[1:])
    crt = image.stem.removeprefix("scan_input_")
    if crt not in CRTS:
        raise SystemExit(f"unexpected scan fixture {image.name}")
    inspect(runner, image, crt)
    cases = reference(crt)
    for engine in ("jit", "interp"):
        run(runner, image, scratch, crt, engine, cases)


if __name__ == "__main__":
    main()
