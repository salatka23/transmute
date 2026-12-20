"""Checked UCRT string and memory operations on Win64 guest buffers.

With no arguments, check the export inventory and build the independent oracle.
With RUNNER EXE SCRATCH, compare the actual guest results from both engines.
"""
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import time


def check_exports():
    here = Path(__file__).resolve().parent
    imports = (here / "ucrt_strings_ucrtbase.def").read_text().split("EXPORTS")[1].split()
    source = (here.parents[2] / "src/win64/runtime/crt_strings.cpp").read_text()
    missing = set(imports) - {"_errno"} - set(re.findall(r'"(\w+)"', source))
    if missing:
        raise SystemExit("Missing checked CRT strings: " + ", ".join(sorted(missing)))


def wide(text):
    return text.encode("utf-16le")


def expected():
    # Microsoft Learn CRT reference, _TRUNCATE and errno constants. A successful
    # or explicitly truncated operation preserves the initial errno sentinel.
    rows = []

    def add(label, result=0, data=b"", next_offset=0, errno=None):
        if errno is None:
            errno = result if result in (14, 22, 34) else 71
        header = struct.pack("<IIII", result, errno, next_offset, len(data))
        rows.append((label, header + bytes(data)))

    # Compute in bytes so a finite UTF-16 count can split a surrogate pair.
    truncate = (1 << 64) - 1
    for width, source in ((1, b"h\xefZ"), (2, wide("雪🐱"))):
        nul = bytes(width)
        for prefix in (b"", b".".ljust(width, b"\0")):
            op = ("str" if width == 1 else "wcs") + ("ncat_s" if prefix else "ncpy_s")
            for cap in range(2 if prefix else 1, 7):
                for count in (0, 1, 2, 3, 4, 0xffffffff, truncate - 1, truncate):
                    label = f"{op}({cap=}, {count=})"
                    wanted = prefix + source[:count * width]
                    room = (cap - 1) * width
                    if len(wanted) > room and count != truncate:
                        add(label, 34, nul)
                    else:
                        value = (wanted[:room] + nul).ljust(cap * width, b"Z")
                        add(label, 80 if len(wanted) > room else 0, value)

    add("copy exact", 0, b"abc\0.")
    add("concatenate exact", 0, b"abcDE\0.")
    add("concatenate overflow", 34, b"\0")
    add("copy overflow", 34, b"\0")
    add("empty source", 0, b"\0")
    add("null destination", 22)
    add("zero capacity", 22, b"?")
    add("invalid capacity", 22, b"?")
    add("null source", 22, b"\0")
    add("zero count null copy")
    add("zero count null append")
    add("zero count append", 0, b"!\0")
    add("zero count copy", 0, b"\0\0")
    add("null counted source", 22, b"\0")
    add("wide copy", 0, wide("A雪\0#"))
    add("wide append", 0, wide("A雪猫\0#"))
    add("wide append overflow", 34, bytes(2))
    add("wide copy overflow", 34, bytes(2))
    add("wide null destination", 22)
    add("wide zero capacity", 22, wide("Z"))
    add("wide zero count", 0, bytes(2))
    add("wide unterminated destination", 22, bytes(2))
    add("wide null source", 22, bytes(2))
    add("narrow fill", 0, b"\xe1" * 6 + b"\0")
    add("fill with NUL", 0, bytes(3) + b"\xe1" * 3 + b"\0")
    add("null fill", 22)
    add("zero capacity fill", 22, b"\0")
    add("excessive fill count", 22, b"\0")
    add("wide counted fill", 0, wide("ΩΩC\0!"))
    add("wide fill", 0, wide("猫猫猫\0!"))
    add("wide zero count fill", 0, wide("猫猫猫\0!"))
    add("wide fill up to NUL", 0, wide("zzz\0!"))
    add("wide unterminated fill", 22, bytes(2))

    raw = b"\xaa\0\xff?\x04\x05\x06\xbb"
    add("binary copy", 0, raw)
    add("short move", 34, raw)
    add("null source move", 22, raw)
    add("oversized copy", 34, b"\xaa" + bytes(3) + raw[4:])
    raw = b"\xaa" + wide("Y雪\0") + b"\xbb"
    add("unaligned wide copy", 0, raw)
    add("oversized wide move", 34, raw)
    add("null wide copy", 22, b"\xaa" + bytes(6) + b"\xbb")
    for op in ("memcpy_s", "memmove_s", "wmemcpy_s", "wmemmove_s"):
        add(f"{op} empty range")
    add("null move destination", 22)
    add("copy to empty buffer", 34, b"\xaa")
    add("invalid move capacity", 22, b"\xaa")
    add("invalid copy capacity", 22, b"\xaa")

    null = 0xffffffff
    left = b",,ab\0,cd|ef\0"
    right = b"\xf1X\0Y\0"
    add("missing initial token", null, b",,ab,,cd|ef\0", null, 22)
    add("first token", 2, left, 5)
    add("second stream", 1, right, 3)
    add("missing delimiters", null, left, 5, 22)
    left = left.replace(b"|", b"\0")
    add("changed delimiters", 6, left, 9)
    add("resume second stream", 3, right, 4)
    add("empty delimiter set", 9, left, 11)
    add("end of stream", null, left, 11)
    add("missing context", null, left, 11, 22)
    add("split wide unit", 0, wide("雪猫雪Z\0"))
    tokenized = wide("雪猫\0Z\0")
    add("wide token", 2, tokenized, 6)
    add("only delimiters left", null, tokenized, 8)
    add("wide exhaustion", null, tokenized, 8)
    add("invalid wide delimiters", null, tokenized, 8, 22)

    # Inaccessible non-null addresses follow the runtime's checked CRT
    # convention (EFAULT), independent of the null-parameter rules above.
    add("counted page end", 0, b"ABC\0.")
    add("page end overflow", 34, b"\0")
    add("page end truncation", 80, b"AB\0")
    add("read beyond page", 14)
    add("inaccessible terminator", 14, b"ABC")
    add("destination page end", 0, b"a|\0")
    add("last delimiter", 0, b"a\0\0", 2)
    add("terminal NUL", null, b"a\0\0", 2)
    add("zero-length inaccessible range")
    add("copy rejects before read", 34, bytes(3))
    add("move rejects before read", 34, bytes(3))
    add("wide source page end", 0, struct.pack("<3H", 0x1234, 0x5678, 0))
    add("full wide destination", 34, bytes(2))
    add("inaccessible wide terminator", 14, struct.pack("<2H", 0x1234, 0x5678))
    add("wide destination page end", 0, wide("猫\0"))
    add("wide empty append", 0, wide("猫\0"))
    add("wide memory page end", 0, wide("雪\0"))
    add("wide full clear", 34, bytes(4))
    add("inaccessible move source", 14, bytes(4))
    add("empty fill page end", 0, b"\0")
    add("unterminated page end", 22, b"\0")
    span = bytearray((i * 29 + i // 256) % 256 for i in range(8224))
    span[13:13+8201] = span[:8201]
    add("overlap backward", 0, span)
    span[1:1+8202] = span[13:13+8202]
    add("overlap forward", 0, span)
    span[1:1+8202] = bytes(8202)
    add("multi-page clear", 22, span)
    add("thread errno isolation", errno=61)
    return rows


def verify(rows, data):
    start = 0
    for label, want in rows:
        got = data[start:start+len(want)]
        if got != want:
            pos = next((i for i, pair in enumerate(zip(got, want)) if pair[0] != pair[1]), len(got))
            raise AssertionError(f"{label} at byte {pos}: got {got[pos:pos+24].hex()}, "
                                 f"expected {want[pos:pos+24].hex()}")
        start += len(want)
    if start != len(data):
        raise AssertionError(f"unexpected {len(data) - start} trailing guest bytes")


def run(rows, runner, fixture, scratch):
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            before = time.monotonic()
            result = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=25)
            elapsed = (time.monotonic() - before) * 1000
            reports = [json.loads(line) for line in result.stderr.splitlines() if line.startswith(b"{")]
            if result.returncode or len(reports) != 1:
                raise SystemExit(f"{engine} exit={result.returncode} {result.stderr[:512]!r}")
            stats = reports[0]
            assert stats["exit_code"] == stats["exceptions"] == stats["fallback"] == 0, stats
            assert stats["host"] == "arm64" and stats["workers"] == 1, stats
            assert stats["services"] >= len(rows) * 2, stats
            if engine == "jit":
                assert stats["jit_instructions"] and stats["jit_blocks"] and not stats["interpreted"], stats
            else:
                assert stats["interpreted"] and stats["jit_blocks"] == stats["jit_instructions"] == 0, stats
            verify(rows, result.stdout)
            print(f"ucrt_strings {engine} {elapsed:.2f} ms, {len(rows)} results, "
                  f"{stats['services']} services, {stats['jit_instructions']} JIT instructions, "
                  f"{stats['interpreted']} interpreted, {stats['fallback']} fallback")


if __name__ == "__main__":
    start = time.perf_counter()
    rows = expected()
    if len(sys.argv) == 1:
        check_exports()
        payload = b"".join(row for _, row in rows)
        verify(rows, payload)
        print(f"oracle {len(rows)} results, {len(payload)} bytes, "
              f"{(time.perf_counter() - start) * 1000:.2f} ms")
    elif len(sys.argv) == 4:
        run(rows, *map(Path, sys.argv[1:]))
    else:
        raise SystemExit("usage: ucrt_strings.py [RUNNER EXE SCRATCH]")
