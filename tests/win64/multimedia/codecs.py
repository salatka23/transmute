"""Compare what codecs.c sends through transforms with what comes out."""

from pathlib import Path
import subprocess
import sys
import tempfile

from samples import FRAMES, check_film, check_sound, film, tone


def main():
    runner, fixture, scratch = sys.argv[1:]
    sound, pictures = tone(), film()
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as folder:
            root = Path(folder)
            (root / "tone.pcm").write_bytes(sound)
            (root / "film.rgb").write_bytes(pictures)
            result = subprocess.run([runner, "--engine", engine, "--prefix", folder, fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
            assert not result.returncode, f"{engine}: codecs.c line {result.returncode}: {result.stderr.decode()[-2000:]}"
            assert result.stdout == b"sound and pictures\n", result.stdout
            check_sound((root / "tone.out").read_bytes())
            check_film(pictures, (root / "film.out").read_bytes())
        print(f"{engine}: a tone and {FRAMES} pictures come back")


main()
