"""Known answers for the AMD64 UCRT guest. No host C printf or Windows DLL.

Contracts: Microsoft Learn, Format specification syntax, printf_p positional
parameters, vsnprintf / vsnprintf_s behavior tables and Unicode stream I/O
in text and binary modes. The virtual ANSI code page is UTF-8. Independent
Python decimal and integer conversions supply the numerical answers.
"""
from decimal import Decimal, ROUND_HALF_EVEN, ROUND_HALF_UP, localcontext
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


UNCHANGED = 63
EBADF, EFAULT, EINVAL, ERANGE, EILSEQ = 9, 14, 22, 34, 42
GUARD = b"\xa5"


def units(text, wide=False):
    return text.encode("utf-16le" if wide else "utf-8")


def length(text, wide=False):
    return len(units(text, wide)) // (2 if wide else 1)


def header(result, error=UNCHANGED):
    return struct.pack("<ii", result, error)


def halfway_answers(rounding):
    with localcontext() as context:
        context.rounding = rounding
        # The inputs are exactly representable. Express the scientific
        # cases as scaled decimal magnitudes, independent of host libm.
        a = Decimal("2.5")
        b = Decimal("0.125")
        c = Decimal("1.25")
        return (f"{a:.0f}|{-a:+.0f}|{b:.2f}|{Decimal('8.5'):.0f}.|"
                f"{c:.1f}e+00|{c:.1f}|{a:.0f}e+01|{c:.1f}e+02")


def reference():
    cases = []
    files = {}

    def buffer(label, cap, content=None, result=None, error=UNCHANGED, *, wide=False, nul=True):
        # The PE reports both adjacent guard units and the whole supplied
        # region, including untouched bytes after the terminator.
        step = 2 if wide else 1
        data = bytearray(GUARD * ((cap+2)*step))
        if content is not None:
            payload = units(content, wide)
            if result is None:
                result = len(payload)//step
            if nul:
                payload += bytes(step)
            assert len(payload) <= cap*step, label
            data[step:step+len(payload)] = payload
        cases.append((label, header(result, error) + data))

    buffer("flags", 48, f"fmt {39:#08x}:{-12:+06d}:{'grape':<5.3s}:che %")
    integers = (-1, -3, -(2**31), 2**32-1, -(2**63), 2**64-1, -19, 2**32+1, -5, 17)
    buffer("LLP64", 192, "/".join(map(str, integers)))
    buffer("addresses", 80, f"{0x1234abcd:016X}/{0:016X}/{42:#x}/0{8:o}/0//{171:#08X}")
    buffer("multibyte strings", 64, "🌍:π:Ω:猫:xy:π:🌍:(null):\0!")
    buffer("star width and precision", 64, f"{7.25:<8.2f}/all/{-9:4d}/{1.5:7f}")
    legacy, even = halfway_answers(ROUND_HALF_UP), halfway_answers(ROUND_HALF_EVEN)
    assert legacy == "3|-3|0.13|9.|1.3e+00|1.3|3e+01|1.3e+02"
    assert even == "2|-2|0.12|8.|1.2e+00|1.2|2e+01|1.2e+02"
    buffer("legacy halves", 64, legacy)
    buffer("nearest even", 64, even)
    buffer("three-digit exponents", 64, "+1.250e+000/1.25E+005/   1.25E-002/1.00e+100")
    buffer("hex floats", 80, f"{1.5.hex()}/{1.0.hex().upper()}/0x1p+0/0X1.P+0/+0x001.40p+0")
    buffer("nonfinite", 64, "-0.00/+inf/-INF/nan/NAN(SNAN)/-nan(ind)")
    with localcontext() as context:
        context.rounding = ROUND_HALF_UP
        buffer("exact decimal at 54 places", 64, f"{Decimal.from_float(0.1):.54f}")
    buffer("Windows wide specifiers", 48, "猫🌍/é/π/A/W/s/%/x🌍/Ω", wide=True)
    buffer("ISO wide specifiers", 48, "narrow/猫/u/Ω/π/h/π/c/+2.62", wide=True)
    buffer("embedded wide NUL", 8, "a\0bé", wide=True)

    sample = "abcdef"
    for policy in ("bounded", "legacy", "C99"):
        for cap in range(9):
            label = f"{policy} capacity {cap}"
            if policy == "legacy":
                buffer(label, cap, sample[:cap], 6 if cap >= 6 else -1, nul=cap > 6)
            else:
                written = sample[:cap-1] if cap else None
                # Without a policy flag a cut text returns -2, and no room at all -1.
                buffer(label, cap, written, 6 if policy == "C99" or cap > 6 else -2 if cap else -1)
        buffer(f"{policy} query", 0, result=length(f"π:{1.25:<7.2f}:11"))
    buffer("null destination with capacity", 3, None, -1, EINVAL)
    buffer("secure fit", 4, "abc")
    buffer("secure overflow", 4, "", -1, ERANGE)
    buffer("secure zero capacity", 0, None, -1, EINVAL)
    buffer("secure null", 0, None, -1, EINVAL)
    buffer("explicit limit", 8, "abc", -1)
    buffer("exact limit", 8, "abc")
    buffer("limit exceeds capacity", 4, "", -1, ERANGE)
    buffer("_TRUNCATE", 4, "abc", -1)
    buffer("_TRUNCATE single slot", 1, "", -1)
    buffer("limit zero", 8, "", -1)
    buffer("all zero", 0, result=0)
    buffer("wide legacy fit", 3, "a🌍", wide=True, nul=False)
    buffer("wide C99", 4, "a🌍", 4, wide=True)
    buffer("wide query", 0, result=length("a🌍é", True), wide=True)
    buffer("wide secure", 4, "a🌍", wide=True)
    buffer("wide secure overflow", 3, "", -1, ERANGE, wide=True)
    buffer("wide _TRUNCATE", 4, "abc", -1, wide=True)
    buffer("wide limit", 8, "猫π", -1, wide=True)
    buffer("wide exact overflow", 2, "", -1, ERANGE, wide=True)
    buffer("positional stars", 48, f"{0.75:7.2f}|Ω|{7:06d}|{0.75:.1f}")
    buffer("positional query", 0, result=length("abc 21 abc"))
    buffer("positional ordinary", 24, "plain 17")
    buffer("wide indexed", 32, f"世界 {42:#08x} 世界", wide=True)
    buffer("wide indexed query", 0, result=length("abc/π", True), wide=True)

    for label in ("disabled %n", "incomplete", "null format", "mixed positions", "omitted position"):
        buffer(label, 8, "", -1, EINVAL)
    buffer("position type conflict", 8, "", -1, EINVAL, wide=True)
    buffer("conflicting modes", 8, None, -1, EINVAL)
    buffer("old MSVCRT", 8, "old")
    buffer("unknown high bit", 8, None, -1, EINVAL)
    buffer("explicit locale", 8, "good") # formats like the C locale
    buffer("INT_MIN width", 8, None, -1, ERANGE)
    buffer("malformed UTF-16", 8, None, -1, EILSEQ)
    buffer("malformed UTF-8", 8, None, -1, EILSEQ, wide=True)
    buffer("precision on page boundary", 4, "xyz")
    cases.append(("atomic page boundary", header(-1, EFAULT) + b"xyz"))
    buffer("inaccessible va_list", 8, None, -1, EFAULT)
    buffer("wrapping va_list", 8, None, -1, EFAULT)

    def stream(label, path, text, *, wide=False):
        count = length(text, wide)
        binary = path.endswith(".bin")
        payload = units(text if binary else text.replace("\n", "\r\n"), binary and wide)
        if path == "stdout":
            cases.append((label, payload + header(count)))
        else:
            files[path] = files.get(path, b"") + payload
            cases.append((label, header(count)))

    stream("buffered FILE", "narrow.bin", "line 7 \0\n")
    stream("secure FILE", "narrow.bin", f"{42:#06x}:{1.125:.2f}:π\n")
    stream("positional FILE", "narrow.bin", f"end<{-3:04d}>")
    cases.append(("closed FILE", header(-1, EBADF)))
    cases.append(("read-only FILE", header(-1, EBADF)))
    cases.append(("null FILE", header(-1, EINVAL)))
    stream("binary wide FILE", "wide.bin", "猫\0s🌍\n", wide=True)
    stream("secure wide FILE", "wide.bin", f"{7:+05d}/π", wide=True)
    stream("indexed wide FILE", "wide.bin", "終:AB", wide=True)
    stream("wide text FILE", "wide.txt", "猫🌍:test\n", wide=True)
    stream("narrow text FILE", "wide.txt", "N:9\n")
    cases.append(("invalid secure FILE format", header(-1, EINVAL)))
    stream("current stdout", "stdout", f"stdout {2**32+1} {1.25:.1f}\n")
    stream("wide stdout", "stdout", "wide:π\n", wide=True)
    assert files["wide.bin"][:12] == bytes.fromhex("2b73 0000 7300 3cd8 0ddf 0a00")
    assert files["wide.txt"].endswith(b"test\r\nN:9\r\n")
    return cases, files


def inspect(runner, image):
    response = subprocess.run([runner, "--inspect-imports", image], stdin=subprocess.DEVNULL,
                              capture_output=True, check=True, timeout=5)
    info = json.loads(response.stdout)
    if info["machine"] != "amd64" or info["dll"]:
        raise SystemExit("UCRT fixture must be an AMD64 PE executable")
    wanted = set()
    for library in ("kernel32", "ucrtbase"):
        definition = Path(__file__).with_name(f"ucrt_format_{library}.def").read_text()
        wanted.update((library + ".dll", symbol, "service")
                      for symbol in definition.split("EXPORTS")[1].split())
    actual = {(row["library"], row["target"], row["binding"]) for row in info["imports"]}
    if wanted != actual:
        raise SystemExit(f"Unexpected UCRT guest imports {sorted(wanted ^ actual)}")


def compare(engine, observed, cases):
    offset = 0
    for name, expected in cases:
        got = observed[offset:offset+len(expected)]
        if got != expected:
            pos = next((i for i, pair in enumerate(zip(got, expected)) if pair[0] != pair[1]), len(got))
            raise SystemExit(f"{engine} {name} mismatch at byte {offset+pos}, "
                             f"got {got[pos:pos+28]!r}, expected {expected[pos:pos+28]!r}")
        offset += len(expected)
    if offset != len(observed):
        raise SystemExit(f"{engine} {len(observed)-offset} trailing bytes")


def run(runner, image, scratch, engine, cases, files):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        start = time.perf_counter()
        proc = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", image],
                              stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
        elapsed = (time.perf_counter()-start)*1000
        try:
            stats = json.loads(proc.stderr)
        except (ValueError, UnicodeError):
            raise SystemExit(f"{engine} exit {proc.returncode}, stderr {proc.stderr[-900:]!r}") from None
        if proc.returncode or stats["exit_code"] or stats["exceptions"] or stats["fallback"]:
            raise SystemExit(f"{engine} guest line {stats['exit_code']}, exit {proc.returncode}, "
                             f"{stats['exceptions']} exceptions, {stats['fallback']} fallback, "
                             f"{len(proc.stdout)} stdout bytes")
        if (stats["host"] != "arm64" or stats["services"] < len(cases) or
                (stats["jit_blocks"] > 0) != (engine == "jit") or
                (stats["jit_instructions"] > 0) != (engine == "jit") or
                (stats["interpreted"] > 0) != (engine == "interp") or
                stats["appkit_events"] or stats["workers"]):
            raise SystemExit(f"{engine} missing execution evidence or unexpected UI/worker activity")
        compare(engine, proc.stdout, cases)
        for path, data in files.items():
            compare(engine, (Path(root)/path).read_bytes(), [(path, data)])
        print(f"UCRT {engine} {len(cases)} records, {len(proc.stdout)} stdout bytes, "
              f"{stats['services']} services, {stats['jit_blocks']} JIT blocks, "
              f"{stats['jit_instructions']} JIT / {stats['interpreted']} interpreted instructions, "
              f"{stats['fallback']} fallback, {elapsed:.2f} ms")


def main():
    start = time.perf_counter()
    cases, files = reference()
    elapsed = (time.perf_counter()-start)*1000
    stdout = b"".join(payload for _, payload in cases)
    print(f"UCRT reference {len(cases)} records, {len(stdout)} stdout bytes, "
          f"{len(files)} files ({sum(map(len, files.values()))} bytes), {elapsed:.3f} ms")
    if sys.argv[1:] == ["--reference-only"]:
        compare("reference", stdout, cases)
        return
    if len(sys.argv) != 4:
        raise SystemExit("verify.py RUNNER UCRT_FORMAT.EXE SCRATCH | --reference-only")
    runner, image, scratch = map(Path, sys.argv[1:])
    inspect(runner, image)
    for engine in ("interp", "jit"):
        run(runner, image, scratch, engine, cases, files)


if __name__ == "__main__":
    main()
