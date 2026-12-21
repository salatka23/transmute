"""Independent PCM and WinMM wire answers for the freestanding AMD64 guest."""

import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
from typing import NamedTuple


# In the same order as the guest's RECORD calls. These also specify our
# offline device's choices for malformed inputs and unsupported features.
ERRORS = (
    2, 11, 11, 9, 11,                       # caps and error text
    97, 97, 97, 97, 97, 97, 97,             # timer arguments and unmatched ends
    2, 10, 11, 11, 11, 11, 11, 11, 11,      # device, flags, callbacks and pointers
    *([32] * 15),                            # unsupported and malformed formats
    11, 1, *([11] * 6),                     # ID, position and header parameters
    34, 34, 4, 34, 34,                      # unprepared, forged and wrong owner
    11, 11, 11, 11, 11,                     # size, pointer, no data and flags
    33, 33, 33,                             # resubmit, unprepare and close while queued
    5, 2, 5, 5, 5, 5, 5, 5, 34,             # retired device and registration
)
TAG = 0x6d6d7063
MARKER = 0x7ae1bcf0


class Case(NamedTuple):
    name: str
    wire: bytes
    frames: int = 0
    checksum: int = 0
    callbacks: int | None = 0  # None: depends on timing
    workers: int = 0
    audio: str = "instant"


def checksum(data):
    value = 0xcbf29ce484222325
    for byte in data:
        value = (value ^ byte) * 0x100000001b3 & 0xffffffffffffffff
    return value


def capabilities():
    def caps(encoding, size):
        label = "Transmute Offline PCM".encode(encoding)
        return (struct.pack("<HHI", 0, 1, 0x100) + label.ljust(size, b"\0") +
                struct.pack("<IHHI", 0xfffff, 2, 0, 0x2c))

    ansi = caps("ascii", 32)
    return (ansi + b"\xe7" + caps("utf-16le", 64) + b"\x8c" + ansi[:11] + b"\xa5" +
            b"Buffer not prepared\0" + "Unsuppo\0".encode("utf-16le") + b"\xaa\x55" +
            struct.pack("<II", 1, 1_000_000))


def positions(frames, alignment, rate):
    # Samples and bytes are kept; any other unit is answered in bytes.
    size = (4, frames * alignment)
    answers = ((2, frames), size, size, size)
    return b"".join(struct.pack("<III", kind, value, MARKER) for kind, value in answers)


def mulaw(code):
    # ITU-T G.711: sign, three bits of exponent, four of mantissa, inverted.
    code ^= 0xff
    value = ((((code & 15) << 3) + 132) << (code >> 4 & 7)) - 132
    return -value if code & 128 else value


def scaled(samples, left, right):
    return struct.pack(f"<{len(samples)}h", *(int(s * (right if i % 2 else left) / 65535) for i, s in enumerate(samples)))


def pcm(samples, bits, channels):
    def signed(value):
        if bits == 8:
            return (value - 128) * 256
        if bits == 16:
            return value
        if math.isnan(value):
            return 0
        # Clip before converting infinities. Quantize toward zero, including
        # the negative half of the interval, and saturate the positive rail.
        return min(32767, int(32768 * max(-1, min(1, value))))

    single = [signed(s) for s in samples]
    stereo = single if channels == 2 else [s for s in single for _ in range(2)]
    return struct.pack(f"<{len(stereo)}h", *stereo)


def reference():
    samples = {
        8: (0, 1, 127, 128, 129, 254, 255, 37, 240, 64, 200, 191),
        16: (-32768, 32767, -1, 0, 1, -32767, 32766, 4660, -21555, -32640, 255, -256),
        32: (-math.inf, math.inf, math.nan, -0.0, 2**-149, -2**-149, -1, 1, -2, 2,
             -0.25, 0.5, 2**-24 - 1, 1 - 2**-24, 0.6, -0.6, -(2**-15), 2**-15),
    }
    # Fixed independent sanity vectors for the reference itself.
    assert checksum(b"hello") == 0xa430d84680aabd0b
    assert pcm([0, 128, 255], 8, 1) == bytes.fromhex("00800080 00000000 007f007f")
    assert pcm(samples[32], 32, 2) == bytes.fromhex(
        "0080 ff7f 0000 0000 0000 0000 0080 ff7f 0080 ff7f 00e0 0040 0180 ff7f cc4c 34b3 ffff 0100")
    cases = [Case("metadata", capabilities()),
             Case("errors", struct.pack(f"<{len(ERRORS)}I", *ERRORS))]
    for index, rate in enumerate((8000, 11025, 22050, 44100, 48000, 96000)):
        channels = index % 2 + 1
        bits = (8, 16, 32)[index // 2]
        frames = 3 + len(samples[bits]) // channels
        alignment = channels * bits // 8
        data = pcm(samples[bits], bits, channels)
        wire = positions(frames, alignment, rate) + positions(0, alignment, rate)
        cases.append(Case(f"{bits}bit/{channels}ch", wire, frames, checksum(data[:12] + data)))

    # The first two blocks are cancelled by reset. The original snapshot of
    # A plays, then B, then the single modified frame refilled in WOM_DONE.
    events = ((0x3bb, 0, 0), (0x3bd, 1, 0), (0x3bd, 2, 0), (0x3bd, 1, 2),
              (0x3bd, 2, 5), (0x3bd, 1, 6), (0x3bc, 0, 0))
    wire = (positions(0, 1, 8000) + positions(2, 1, 8000) +
            b"".join(struct.pack("<III", *event) for event in events))
    data = pcm([0x10, 0xf5, 0, 128, 255, 129], 8, 1)
    cases.append(Case("callbacks", wire, 6, checksum(data), len(events), 1))
    cases.append(Case("boundaries", positions(0, 1, 8000)))
    # Stereo PCM16 is already in sink order. Compare directly with raw bytes
    # to catch sample swaps, loss of a tail fragment or a per-write hash reset.
    pattern = bytes((71 + 13*i + i//256) % 256 for i in range(4099*4))
    cases.append(Case("bulk", positions(4099*7, 4, 44100), 4099*7, checksum(pattern*7)))
    # Two frames on a separate stereo stream precede the mono callback run.
    data = struct.pack("<4h", -32768, 32767, -1, 0)
    data += pcm([(11 + 37*i) % 256 for i in range(257)], 8, 1)
    wire = positions(257, 1, 8000) + positions(2, 4, 8000)
    cases.append(Case("refills", wire, 259, checksum(data), 259))
    data = pcm([0x1234, 0x7fff, -0x8000, -1], 16, 1) + pcm([mulaw(c) for c in (0, 0x80, 0xff, 0x7f, 0x55, 0xaa)], 16, 1)
    cases.append(Case("formats", positions(4, 3, 8000) + positions(6, 1, 8000), 10, checksum(data)))
    cases.append(Case("loops", positions(9, 1, 8000), 9, checksum(pcm([0x81, 0x82, 0x7f] * 3, 8, 1))))
    pair = samples[16][:4]
    cases.append(Case("volume", b"", 4, checksum(scaled(pair, 0x4000, 0x8000) + scaled(pair, 0xffff, 0))))
    cases.append(Case("paced", positions(2800, 1, 8000), 2800, checksum(pcm([128] * 2800, 8, 1)), None, workers=1, audio="paced"))
    return cases


def inspect(runner, fixture):
    result = subprocess.run([runner, "--inspect-imports", fixture], stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=10, check=True)
    metadata = json.loads(result.stdout)
    if metadata["machine"] != "amd64" or metadata["dll"]:
        raise SystemExit("Expected an AMD64 PE executable")
    expected = set()
    for library in ("kernel32", "winmm"):
        definition = Path(__file__).with_name(f"multimedia_{library}.def").read_text()
        expected.update((library + ".dll", symbol, "service")
                        for symbol in definition.split("EXPORTS")[1].split())
    actual = {(imp["library"], imp["target"], imp["binding"]) for imp in metadata["imports"]}
    if expected != actual:
        raise SystemExit(f"Unexpected WinMM guest import difference {sorted(expected ^ actual)}")


def run_engine(runner, fixture, scratch, engine, cases):
    start = time.monotonic()
    services = instructions = 0
    for phase, case in enumerate(cases):
        label = f"WinMM {engine} {case.name}"
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            result = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", "--audio", case.audio,
                                     "--arg", str(TAG), "--arg", str(phase), fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=12)
        try:
            stats = json.loads(result.stderr)
        except (ValueError, UnicodeError):
            raise SystemExit(f"{label} exit={result.returncode} stderr={result.stderr[-600:]!r}") from None
        if result.returncode or stats["exit_code"] or stats["exceptions"] or stats["fallback"]:
            raise SystemExit(f"{label} guest line {stats['exit_code']}, exit={result.returncode}, "
                             f"exceptions={stats['exceptions']}, fallback={stats['fallback']}")
        if (stats["host"] != "arm64" or bool(stats["jit_instructions"]) != (engine == "jit") or
                bool(stats["interpreted"]) != (engine == "interp")):
            raise SystemExit(f"{label} ran in an unexpected execution mode")
        if result.stdout != case.wire:
            index = next((i for i, (a, b) in enumerate(zip(result.stdout, case.wire)) if a != b),
                         min(len(result.stdout), len(case.wire)))
            field = f" MMRESULT #{index // 4 + 1}" if phase == 1 else ""
            raise SystemExit(f"{label}{field} byte {index}, got {len(result.stdout)} bytes "
                             f"{result.stdout[index:index+16].hex()}, expected {len(case.wire)} "
                             f"{case.wire[index:index+16].hex()}")
        for key, expected in (("audio_frames", case.frames), ("audio_checksum", case.checksum),
                              ("callbacks", case.callbacks), ("workers", case.workers)):
            if expected is not None and stats.get(key) != expected:
                raise SystemExit(f"{label} {key}={stats.get(key)!r}, expected {expected}")
        services += stats["services"]
        instructions += stats["jit_instructions"] + stats["interpreted"]
    elapsed = (time.monotonic() - start) * 1000
    print(f"WinMM {engine} {len(cases)} guest runs, {services} services, {instructions} instructions, "
          f"{sum(c.frames for c in cases)} exact PCM frames, no fallback, {elapsed:.2f} ms")


def main():
    start = time.monotonic()
    cases = reference()
    elapsed = (time.monotonic() - start) * 1000
    print(f"WinMM reference {len(cases)} cases, {len(ERRORS)} MMRESULTs, "
          f"{sum(len(c.wire) for c in cases)} expected bytes, {sum(c.frames for c in cases)} frames, "
          f"{elapsed:.2f} ms")
    if sys.argv[1:] == ["--reference-only"]:
        for case in cases:
            if case.frames:
                print(f"{case.name:12s} {case.frames:5d} frames 0x{case.checksum:016x}")
        return
    if len(sys.argv) != 4:
        raise SystemExit("verify.py RUNNER MULTIMEDIA.EXE SCRATCH | --reference-only")
    runner, fixture, scratch = map(Path, sys.argv[1:])
    inspect(runner, fixture)
    for engine in ("interp", "jit"):
        run_engine(runner, fixture, scratch, engine, cases)


if __name__ == "__main__":
    main()
