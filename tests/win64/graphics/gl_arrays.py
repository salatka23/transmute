"""Verify CGL client-array exports and raw bottom-up RGBA8 results on both engines."""
from fractions import Fraction
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

from host_gl import require_accelerated_gl

require_accelerated_gl()

WIDTH, HEIGHT = 32, 24
FRAME = WIDTH * HEIGHT * 4
BLACK = (0, 0, 0, 255)


def check_exports():
    here = Path(__file__).resolve().parent
    src = here.parents[2] / "src/win64/graphics"
    core = (src / "gl.cpp").read_text()
    arrays = src / "gl_arrays.inc"
    source = core + (arrays.read_text() if arrays.exists() else "")
    names = set(re.findall(r'"(gl\w+)"', re.search(r'constexpr Name core\[\] = \{(.*?)\};', core, re.S)[1]))
    # Each typed immediate command and its vector form share an array format.
    for name in re.findall(r'\bATTRIBUTE\([^\n]*?,\s*(gl\w+)\)', source):
        names.update((name, name + "v"))
    imports = (here / "gl_arrays.def").read_text().split("EXPORTS")[1].split()
    previous = (here / "gl_opengl32.def").read_text().split("EXPORTS")[1].split()
    assert len(set(imports)) == len(imports) and not set(imports).intersection(previous)
    missing = set(imports) - names
    assert not missing, f"Missing OpenGL exports: {sorted(missing)}"


def expected():
    # Pixel centers strictly avoid both the diagonal and half-byte rounding ties.
    gradient, tiles, sparse = bytearray(), bytearray(), bytearray()
    palette = ((255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255),
               (255, 255, 0, 128), (255, 0, 255, 255), (0, 255, 255, 255))
    for y in range(HEIGHT):
        for x in range(WIDTH):
            u, v = Fraction(2*x+1, 2*WIDTH), Fraction(2*y+1, 2*HEIGHT)
            weights = (1-u-v, u, v)
            assert weights[0] != 0
            if weights[0] > 0:
                rgb = [weight * 255 for weight in weights]
                assert all(channel.denominator != 2 for channel in rgb)
                gradient.extend((*map(round, rgb), 255))
                sparse.extend((255, 128, 64, 32))
            else:
                gradient.extend(BLACK)
                sparse.extend(BLACK)
            tile = BLACK
            for i, color in enumerate(palette):
                dx, dy = x-(2+10*(i % 3)), y-(2+12*(i // 3))
                if 0 <= dx < 8 and 0 <= dy < 8:
                    tile = color
            tiles.extend(tile)
    return bytes(gradient + tiles + bytes(BLACK) * (WIDTH * HEIGHT) + sparse)


def compare(actual, wanted):
    assert len(actual) == len(wanted), (len(actual), len(wanted))
    if actual != wanted:
        offset = next(i for i, (a, b) in enumerate(zip(actual, wanted)) if a != b)
        frame, index = divmod(offset, FRAME)
        y, x = divmod(index // 4, WIDTH)
        start = offset - offset % 4
        name = ("strided", "indexed", "rejected", "sparse")[frame]
        raise AssertionError(f"{name} ({x},{y}) got {actual[start:start+4].hex()} "
                             f"expected {wanted[start:start+4].hex()}")


def main():
    start = time.perf_counter()
    check_exports()
    wanted = expected()
    print(f"oracle_bytes={len(wanted)} elapsed_ms={1000*(time.perf_counter()-start):.2f}")
    if len(sys.argv) == 1:
        return
    runner, fixture, scratch = map(Path, sys.argv[1:])
    for mode in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            home = str(Path(root).resolve())
            env = dict(os.environ, HOME=home, CFFIXED_USER_HOME=home, TMPDIR=home)
            start = time.perf_counter()
            run = subprocess.run(
                [runner, "--engine", mode, "--stats", "--prefix", home, fixture],
                stdin=subprocess.DEVNULL, capture_output=True, timeout=25, env=env,
            )
            elapsed = (time.perf_counter() - start) * 1000
            assert run.returncode == 0, (mode, run.returncode, run.stderr)
            stats = json.loads(run.stderr)
            assert not any(stats[k] for k in ("exit_code", "fallback", "exceptions", "workers")), stats
            assert stats["windows"] == 1 and stats["services"] > 120, stats
            assert stats["host"] == "arm64", stats
            assert (stats["jit_instructions"] > 0) == (mode == "jit"), stats
            assert (stats["interpreted"] > 0) == (mode == "interp"), stats
            compare(run.stdout, wanted)
            print(f"{mode} elapsed_ms={elapsed:.2f} pixels={len(wanted)//4} "
                  f"instructions={stats['jit_instructions'] + stats['interpreted']} services={stats['services']}")


if __name__ == "__main__":
    main()
