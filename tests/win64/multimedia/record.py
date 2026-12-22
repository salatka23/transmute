"""Compare what record.c writes to media files with what it reads from them."""

from pathlib import Path
import subprocess
import sys
import tempfile

from samples import check_film, check_sound, film, tone, turned


def boxes(data, start=0, end=None):
    """The boxes of an MPEG-4 file, with their contents."""
    end = len(data) if end is None else end
    while start < end:
        size, name = int.from_bytes(data[start:start + 4], "big"), data[start + 4:start + 8].decode()
        head = 8
        if size == 1:
            size, head = int.from_bytes(data[start + 8:start + 16], "big"), 16
        assert head <= size <= end - start, (name, size)
        yield name, data[start + head:start + size]
        start += size


def main():
    runner, fixture, scratch = sys.argv[1:]
    sound, pictures = tone(), film()
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as folder:
            root = Path(folder)
            (root / "tone.pcm").write_bytes(sound)
            (root / "film.rgb").write_bytes(pictures)
            result = subprocess.run([runner, "--engine", engine, "--prefix", folder, fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=90)
            assert not result.returncode, f"{engine}: record.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
            assert result.stdout == b"whole, pieces, plain\n", result.stdout
            for name in ("whole", "pieces", "plain"):
                check_sound((root / f"{name}.sound").read_bytes())
            for name in ("whole", "pieces"):
                check_film(turned(pictures), (root / f"{name}.film").read_bytes())
            assert [n for n, _ in boxes((root / "whole.mp4").read_bytes())] == ["ftyp", "mdat", "moov"]
            names = [n for n, _ in boxes((root / "pieces.mp4").read_bytes())]
            assert names[:2] == ["ftyp", "moov"] and names[2:] == ["moof", "mdat"] * (len(names) // 2 - 1), names
            wave = (root / "plain.wav").read_bytes()
            assert wave[:4] == b"RIFF" and int.from_bytes(wave[4:8], "little") == len(wave) - 8 and wave.endswith(sound)
        print(f"{engine}: three files hold what was put into them")


main()
