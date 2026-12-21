"""Independent offscreen OpenGL 1.1 oracle for the AMD64 lighting fixture."""
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import time

from host_gl import require_accelerated_gl

require_accelerated_gl()

HERE = Path(__file__).resolve().parent
WIDTH, HEIGHT = 32, 16
PIXELS = WIDTH * HEIGHT


def check_exports():
    graphics = HERE.parents[2] / "src/win64/graphics"
    core = (graphics / "gl.cpp").read_text()
    table = re.search(r'constexpr Name core\[\] = \{(.*?)\};', core, re.S)[1]
    names = set(re.findall(r'"(gl\w+)"', table))
    for fn in re.findall(r'\bATTRIBUTE\([^\n]*?,\s*(gl\w+)\)', (graphics / "gl_arrays.inc").read_text()):
        names.update((fn, fn + "v"))

    def exports(library):
        return (HERE / f"{library}.def").read_text().split("EXPORTS")[1].split()

    previous = set(exports("gl_opengl32") + exports("gl_arrays") + exports("gl_texture"))
    imports = exports("gl_lighting")
    assert len(set(imports)) == len(imports) and not previous.intersection(imports)
    guest = (HERE / "gl_lighting.c").read_text()
    used = set(re.findall(r'\b(gl\w+)\(', guest.split("enum {", 1)[1]))
    assert used - previous == set(imports), (used - previous - set(imports), set(imports) - used)
    missing = set(imports) - names
    assert not missing, f"Missing {len(missing)} OpenGL lighting exports: {sorted(missing)}"


def rgba(rgb, alpha):
    return bytes(round(255 * min(1, max(0, v))) for v in (*rgb, alpha))


def directional(x, y):
    # Emission + scene and light ambient + Lambert diffuse. The two-sided
    # model reverses the normal of the clockwise upper-right quad.
    emission = 1/16, 1/32, 1/16
    scene = 1/8, 1/4, 1/2
    light = 3/4, 1/2, 1/4
    if x < 0:
        diffuse = 3/4, 1/2, 1/4, 3/4
        cosine = int(y < 0)
    elif y < 0:
        diffuse = tuple(c/255 for c in (64, 160, 224, 192))
        cosine = 1
    else:
        diffuse = 1/4, 3/4, 3/4, 1
        cosine = 1
    rgb = [emission[i] + (scene[i] + 1/8)/4 + cosine*light[i]*diffuse[i] for i in range(3)]
    return rgba(rgb, diffuse[3])


def spotlight(x):
    # Every corner sees the same N.L and N.H with the infinite viewer.
    # Scissoring the two draws changes only which cutoff is visible.
    distance = math.sqrt(3)
    cosine = 1/distance
    half_vector = math.sqrt((1 + cosine)/2)
    cutoff = math.radians(65 if x < 0 else 45)
    spot = cosine**2 if cosine >= math.cos(cutoff) else 0
    weight = spot/(1/4 + distance/4 + distance**2/8)
    emission = 1/32, 1/16, 1/8
    diffuse = 3/4, 1/2, 1/4
    specular = 1/4, 1/8, 1/2
    rgb = [emission[i] + weight*(diffuse[i]*cosine + specular[i]*half_vector**4) for i in range(3)]
    return rgba(rgb, 7/8)


def fog(x, y):
    distance = (0, 5/16, 11/16, 15/16)[int(2*(x+1))]
    if y < 0:
        f = min(1, max(0, (7/8 - distance)/(7/8 - 1/8)))
    else:
        f = math.exp(-(1.25*distance)**(1 if y < .5 else 2))
    color = 224/255, 32/255, 144/255
    haze = 1/8, 3/4, 3/8
    return rgba([f*c + (1-f)*h for c, h in zip(color, haze)], 208/255)


def clipped(x, y):
    # Reversed depth range. The red quad always fails alpha, so it cannot
    # update either depth or stencil. The last pass has depth writes off.
    def depth(z):
        return .75 + (.25-.75)*(z+1)/2

    color, d, s = (0, 0, 0, 255), 1, 0x20
    if x >= -.5 and y >= -.25:
        color, d, s = (32, 192, 64, 255), depth(.5), (s & 0xf0) | (0x53 & 0xf)
    if x < .5:
        if depth(-.5) < d:
            color, d, s = (16, 80, 224, 255), depth(-.5), 0x15
        else:
            s += 1
    if y >= 0:
        if s != 0x24:
            s = 0
        elif depth(.75) < d:
            color = (240, 160, 32, 255)
    return bytes(color), d, s


def expected():
    # Pixel centers, starting at the bottom-left as in glReadPixels.
    blocks = {name: bytearray() for name in ("directional", "spotlight", "fog", "clipped", "depth", "stencil")}
    for row in range(HEIGHT):
        y = (2*row+1)/HEIGHT - 1
        for column in range(WIDTH):
            x = (2*column+1)/WIDTH - 1
            blocks["directional"].extend(directional(x, y))
            blocks["spotlight"].extend(spotlight(x))
            blocks["fog"].extend(fog(x, y))
            color, depth, stencil = clipped(x, y)
            blocks["clipped"].extend(color)
            blocks["depth"].extend(struct.pack("<f", depth))
            blocks["stencil"].append(stencil)
    return blocks


def compare(actual, blocks):
    size = sum(map(len, blocks.values()))
    assert len(actual) == size, f"received {len(actual)} bytes, expected {size}"
    offset = 0
    for name, wanted in blocks.items():
        got = actual[offset:offset+len(wanted)]
        offset += len(wanted)
        if name == "depth":
            # D24 quantization followed by conversion to single precision.
            got, wanted = (struct.unpack(f"<{PIXELS}f", data) for data in (got, wanted))
            tolerance = 2/(2**24-1) + 2**-24
        else:
            # Allow one UNORM8 step for lighting and fog arithmetic.
            tolerance = int(name in ("directional", "spotlight", "fog"))
        for i, (a, b) in enumerate(zip(got, wanted)):
            if abs(a - b) <= tolerance:
                continue
            pixel, channel = (i, "") if len(wanted) == PIXELS else (i//4, "RGBA"[i%4])
            y, x = divmod(pixel, WIDTH)
            raise AssertionError(f"{name} ({x},{y}) {channel} got {a}, expected {b} +/- {tolerance}")


def main():
    start = time.perf_counter()
    blocks = expected()
    if sys.argv[1:] != ["--reference"]:
        check_exports()
    print(f"oracle_bytes={sum(map(len, blocks.values()))} elapsed_ms={1000*(time.perf_counter()-start):.2f}")
    if len(sys.argv) == 1 or sys.argv[1:] == ["--reference"]:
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
                source = (HERE / "gl_lighting.c").read_text().splitlines()
                check = source[line - 1].strip() if 1 <= line <= len(source) else "unknown exit"
                raise AssertionError(f"{mode} gl_lighting.c:{line} {check} {stats}")
            assert run.returncode == 0, (mode, run.returncode, run.stderr)
            assert not any(stats[k] for k in ("fallback", "exceptions", "workers")), stats
            assert stats["windows"] == 1 and stats["host"] == "arm64", stats
            assert (stats["jit_instructions"] > 0) == (mode == "jit"), stats
            assert (stats["interpreted"] > 0) == (mode == "interp"), stats
            compare(run.stdout, blocks)
            print(f"{mode} elapsed_ms={elapsed:.2f} color_pixels={4*PIXELS} depth_stencil_pixels={PIXELS} "
                  f"instructions={stats['jit_instructions'] + stats['interpreted']} services={stats['services']}")


if __name__ == "__main__":
    main()
