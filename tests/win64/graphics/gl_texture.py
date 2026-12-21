"""Check the Win64 OpenGL texture exports and exact offscreen results on both engines."""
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

WIDTH, HEIGHT = 32, 16
HERE = Path(__file__).resolve().parent


def check_exports():
    src = HERE.parents[2] / "src/win64/graphics"
    core = (src / "gl.cpp").read_text()
    table = re.search(r'constexpr Name core\[\] = \{(.*?)\};', core, re.S)[1]
    names = set(re.findall(r'"(gl\w+)"', table))
    for name in re.findall(r'\bATTRIBUTE\([^\n]*?,\s*(gl\w+)\)', (src / "gl_arrays.inc").read_text()):
        names.update((name, name + "v"))

    def exports(library):
        return (HERE / f"{library}.def").read_text().split("EXPORTS")[1].split()

    previous = set(exports("gl_opengl32") + exports("gl_arrays"))
    imports = exports("gl_texture")
    assert len(set(imports)) == len(imports) and not previous.intersection(imports)
    missing = set(imports) - names
    assert not missing, f"Missing OpenGL texture exports: {sorted(missing)}"
    guest = (HERE / "gl_texture.c").read_text()
    used = set(re.findall(r'\b(gl\w+)\(', guest.split("enum {", 1)[1]))
    assert used - previous == set(imports), (used - previous - set(imports), set(imports) - used)


def texel(x, y, patched=False):
    if patched and 1 <= x <= 2 and 1 <= y <= 2:
        return ((255, 0, 0, 64), (0, 255, 0, 128),
                (0, 0, 255, 192), (255, 255, 0, 0))[2*(y - 1) + x - 1]
    return 16 + 64*x, 32 + 64*y, 8 + 16*x + 32*y, 255


def expected():
    # Coordinates are evaluated at pixel centers, with rows starting at the bottom.
    # The bilinear ramp is affine inside the clamped texel centers. All four
    # channels are exact integers, even after filtering.
    repeat, linear, updated = bytearray(), bytearray(), bytearray()
    for y in range(HEIGHT):
        for x in range(WIDTH):
            s = (2*x + 1)*4 // WIDTH - 1
            t = (2*y + 1)*2 // HEIGHT + 2
            repeat.extend(texel(s % 4, t % 4))
            u = min(48, max(0, 2*x + 1 - 8))  # 16 times the horizontal texel coordinate
            v = min(24, max(0, 2*y + 1 - 4))  # 8 times the vertical texel coordinate
            linear.extend((16 + 4*u, 32 + 8*v, 8 + u + 4*v, 255))
            updated.extend(texel(x*4//WIDTH, y*4//HEIGHT, True))

    packed = bytearray([0xa5] * 88)
    for y in range(4):
        for x in range(4):
            i = (y + 1)*16 + (x + 1)*3
            packed[i:i+3] = bytes(texel(x, y, True)[2::-1])
    rgba = bytes(c for y in range(4) for x in range(4) for c in texel(x, y, True))
    return [
        ("repeat", bytes(repeat)), ("linear", bytes(linear)),
        ("packed BGR", bytes(packed)), ("patched RGBA", rgba),
        ("updated", bytes(updated)), ("retained after deletion", rgba),
    ]


def compare(actual, blocks):
    expected_size = sum(len(data) for _, data in blocks)
    assert len(actual) == expected_size, f"received {len(actual)} bytes, expected {expected_size}"
    offset = 0
    for name, wanted in blocks:
        got = actual[offset:offset+len(wanted)]
        if got != wanted:
            i = next(i for i, (a, b) in enumerate(zip(got, wanted)) if a != b)
            where = f"byte {i}"
            if len(wanted) == WIDTH*HEIGHT*4:
                y, x = divmod(i//4, WIDTH)
                where = f"({x},{y}) {'RGBA'[i%4]}"
            raise AssertionError(f"{name} {where} got {got[i]:02x}, expected {wanted[i]:02x}")
        offset += len(wanted)


def main():
    start = time.perf_counter()
    check_exports()
    blocks = expected()
    print(f"oracle_bytes={sum(len(b) for _, b in blocks)} elapsed_ms={1000*(time.perf_counter()-start):.2f}")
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
            try:
                stats = json.loads(run.stderr)
            except json.JSONDecodeError as error:
                raise AssertionError((mode, run.returncode, run.stderr)) from error
            line = stats["exit_code"]
            if line:
                source = (HERE / "gl_texture.c").read_text().splitlines()
                check = source[line - 1].strip() if 1 <= line <= len(source) else "unknown exit"
                raise AssertionError(f"{mode} gl_texture.c:{line} {check} {stats}")
            assert run.returncode == 0, (mode, run.returncode, run.stderr)
            assert not any(stats[k] for k in ("exit_code", "fallback", "exceptions", "workers")), stats
            assert stats["windows"] == 1 and stats["services"] > 120 and stats["host"] == "arm64", stats
            assert (stats["jit_instructions"] > 0) == (mode == "jit"), stats
            assert (stats["interpreted"] > 0) == (mode == "interp"), stats
            compare(run.stdout, blocks)
            print(f"{mode} elapsed_ms={elapsed:.2f} pixels={3*WIDTH*HEIGHT} "
                  f"instructions={stats['jit_instructions'] + stats['interpreted']} services={stats['services']}")


if __name__ == "__main__":
    main()
