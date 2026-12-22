"""Check the samples that foundation.c reads against the files made here."""

import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def wave(rate, samples):
    data = struct.pack(f"<{len(samples)}h", *samples)
    body = b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, rate, 2 * rate, 2, 16) + b"data" + struct.pack("<I", len(data)) + data
    return b"RIFF" + struct.pack("<I", len(body)) + body, data


def tone(rate, seconds):
    return [int(12000 * math.sin(2 * math.pi * 440 * i / rate)) for i in range(int(rate * seconds))]


def boxes(data):
    at = 0
    while at < len(data):
        size, kind = struct.unpack_from(">I4s", data, at)
        header = 8
        if size == 1:
            size, header = struct.unpack_from(">Q", data, at + 8)[0], 16
        size = size or len(data) - at
        yield kind, data[at + header:at + size]
        at += size


def packets(movie):
    """The access units of the only track of an MP4 file."""
    table = next(d for k, d in boxes(movie) if k == b"moov")
    for name in (b"trak", b"mdia", b"minf", b"stbl"):
        table = next(d for k, d in boxes(table) if k == name)
    parts = dict(boxes(table))
    fixed, count = struct.unpack_from(">II", parts[b"stsz"], 4)
    sizes = [fixed] * count if fixed else struct.unpack_from(f">{count}I", parts[b"stsz"], 12)
    width = "Q" if b"co64" in parts else "I"
    offsets = parts.get(b"stco") or parts[b"co64"]
    offsets = struct.unpack_from(f">{struct.unpack_from('>I', offsets, 4)[0]}{width}", offsets, 8)
    runs = [struct.unpack_from(">III", parts[b"stsc"], 8 + 12 * i) for i in range(struct.unpack_from(">I", parts[b"stsc"], 4)[0])]
    out, index = [], 0
    for chunk, at in enumerate(offsets, 1):
        for _ in range(next(r[1] for r in reversed(runs) if r[0] <= chunk)):
            out.append(movie[at:at + sizes[index]])
            at += sizes[index]
            index += 1
    assert index == count
    return out


def samples(path):
    data, at, out = path.read_bytes(), 0, []
    while at < len(data):
        size, = struct.unpack_from("<I", data, at)
        out.append(data[at + 4:at + 4 + size])
        at += 4 + size
    return out


def main():
    runner, fixture, scratch = sys.argv[1:]
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as folder:
            root = Path(folder)
            file, sound = wave(8000, tone(8000, 0.75))
            (root / "tone.wav").write_bytes(file)
            (root / "noise.wav").write_bytes(b"not a wave file " * 64)
            (root / "source.wav").write_bytes(wave(44100, tone(44100, 0.5))[0])
            subprocess.run(["/usr/bin/afconvert", "-f", "m4af", "-d", "aac", root / "source.wav", root / "tone.m4a"], check=True)
            result = subprocess.run([runner, "--engine", engine, "--prefix", folder, fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
            assert not result.returncode, f"{engine}: foundation.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
            assert result.stdout == b"read the sources\n", result.stdout
            assert b"".join(samples(root / "wave.out")) == sound, "the PCM samples differ"
            wanted, got = packets((root / "tone.m4a").read_bytes()), samples(root / "aac.out")
            assert got == wanted, f"{len(got)} AAC samples, {len(wanted)} in the file"
        print(f"{engine}: PCM and {len(got)} AAC access units match the files")


main()
