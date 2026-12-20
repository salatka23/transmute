"""Independent byte oracle for off-screen Win64 GDI drawing on both engines."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


# DWORDs in guest BI_RGB memory, independent of the COLORREF encoding.
RED, GREEN, BLUE, GOLD = 0xe02010, 0x20b030, 0x102ac0, 0xf0c020
WIDTH, HEIGHT = 48, 32


def seed(x, y):
    return 0x80000000 | ((0x112233 + (y * WIDTH + x) * 0x10307) & 0xffffff)


def frame(x, y, left, top, right, bottom, pen=RED, brush=GREEN, thickness=1):
    if left <= x < right and top <= y < bottom:
        edge = min(x - left, right - 1 - x, y - top, bottom - 1 - y)
        if edge < thickness:
            return pen
        if brush is not None:
            return brush
    return seed(x, y)


def strokes(x, y):
    if y == 27 or (x, y) in ((0, 30), (1, 30), (2, 30), (3, 29), (4, 29), (5, 29),
                             (6, 29), (7, 29), (8, 29), (9, 28), (10, 28)):
        return RED
    if 12 <= y < 24:
        if x < 15:
            return frame(x, y, 1, 12, 14, 24)
        if x < 30:
            return frame(x, y, 16, 12, 29, 24, brush=None)
        # With PS_NULL both dimensions are shortened by one pixel.
        return GREEN if 31 <= x < 45 and y < 23 else seed(x, y)
    if ((y in (1, 5) and 1 <= x <= 13) or (x == 13 and 1 <= y <= 5) or
            (x == 1 and 3 <= y <= 5) or (y == 3 and 4 <= x <= 12) or
            (x == 3 and 3 <= y <= 9) or (y == 9 and 3 <= x < 10)):
        return RED
    if 16 <= x <= 32 and (y == 9 - abs(x - 24) or (x == 32 and 1 <= y < 9)):
        return RED
    if 35 <= x <= 45 and 1 <= y <= 9 and (x >= 40 or y <= 5):
        edge = x in (35, 45) or y in (1, 9) or (x == 40 and y >= 5) or (x <= 40 and y == 5)
        return RED if edge else GREEN
    return seed(x, y)


def mapping(x, y):
    if not (7 <= x < 44 and 5 <= y < 27) or (17 <= x < 23 and 10 <= y < 18):
        return seed(x, y)
    if (x, y) == (40, 25):
        return RED
    if 8 <= x < 13 and 25 <= y < 27:
        return GREEN
    if 25 <= x < 33 and 6 <= y < 10 and (x in (25, 32) or y in (6, 9)):
        return GOLD
    if (26 <= x < 31 and 25 <= y < 27) or (37 <= x < 42 and 20 <= y < 22):
        return GOLD
    if y == 11:
        return BLUE
    if 26 <= x < 34 and 14 <= y < 21:
        return frame(x, y, 26, 14, 34, 21, BLUE, GOLD)
    return frame(x, y, 5, 2, 37, 24)


# Hand-specified top halves, mirrored about the middle scan line.
OVAL = ("...RRRRR...", ".RRGGGGGRR.", ".RGGGGGGGR.", "RGGGGGGGGGR", "RGGGGGGGGGR")
ROUND = ("..RRRRRRRRRRRRRRR..", ".RGGGGGGGGGGGGGGGR.", "RGGGGGGGGGGGGGGGGGR",
         "RGGGGGGGGGGGGGGGGGR", "RGGGGGGGGGGGGGGGGGR")


def curves(x, y):
    for left, top, rows in ((1, 1, OVAL), (14, 1, OVAL), (27, 1, ROUND), (1, 12, OVAL), (1, 22, OVAL)):
        if left <= x < left + len(rows[0]) and top <= y < top + 9:
            if top == 22 and x < 7:
                return seed(x, y)
            mark = rows[4 - abs(y - top - 4)][x - left]
            if mark == "R":
                return RED
            if mark == "G" and left != 14:
                return GREEN
    if y >= 12 and x >= 14:
        return frame(x, y, 14 if x < 26 else 27, 12, 25 if x < 26 else 46, 21, BLUE, GREEN, 3)
    return seed(x, y)


def winding(x, y):
    if 1 <= y < 14:
        if (1 <= x < 22 and not (5 <= x < 18 and 4 <= y < 11)) or 25 <= x < 46:
            return GREEN
    if x >= 1 and y >= 17 and x + y < 31:
        return GREEN
    if y == 23 and 33 <= x <= 45:
        return RED
    return frame(x, y, 18, 17, 30, 30, brush=None)


def mixing(x, y):
    d = seed(x, y)
    if y == 12 and 3 <= x < 39:
        return d & 0xffffff
    if 19 <= y <= 23 and not (20 <= x < 23 and 20 <= y < 23):
        overhang = 1 if y in (19, 23) else 2
        if 10 - overhang <= x <= 34 + overhang:
            return BLUE
    if y != 1 and not 3 <= y < 9:
        return d
    p = GREEN if x % 3 == 1 and 4 <= y < 8 else RED
    # Explicit R2_* Boolean operations, including a true no-op on alpha.
    ops = (0, ~(d | p), d & ~p, ~p, p & ~d, ~d, d ^ p, ~(d & p),
           d & p, ~(d ^ p), d, d | ~p, p, p | ~d, d | p, 0xffffff)
    return d if x // 3 == 10 else ops[x // 3] & 0xffffff


def reference():
    panels = []
    for fn in (strokes, mapping, curves, winding, mixing, seed):
        values = [fn(x, y) for y in range(HEIGHT) for x in range(WIDTH)]
        panels.append((fn.__name__, struct.pack(f"<{len(values)}I", *values)))
    padded = bytearray([0x55] * (9 * 36))
    for y in range(9):
        for x in range(11):
            if y == 8 and 6 <= x <= 10:
                value = RED
            elif x < 8 and y < 5:
                value = GREEN if 1 <= x <= 6 and 1 <= y <= 3 else RED
            else:
                continue
            offset = (8 - y) * 36 + x * 3
            padded[offset:offset + 3] = value.to_bytes(3, "little")
    panels.append(("bottom-up", bytes(padded)))
    return panels


def inspect(runner, exe, env):
    proc = subprocess.run([runner, "--inspect-imports", exe], capture_output=True, check=True,
                          env=env, stdin=subprocess.DEVNULL, timeout=5)
    info = json.loads(proc.stdout)
    exports = Path(__file__).with_suffix(".def").read_text().split("EXPORTS")[1].split()
    imported = {(item["library"], item["target"]) for item in info["imports"]}
    missing = {("gdi32.dll", symbol) for symbol in exports} - imported
    if info["machine"] != "amd64" or info["dll"] or missing:
        raise SystemExit(f"Expected AMD64 executable with drawing imports, missing {sorted(missing)}")
    if any(item["binding"] != "service" for item in info["imports"]):
        raise SystemExit("Unbound drawing import")


def verify(engine, panels, proc):
    try:
        stats = json.loads(proc.stderr)
    except ValueError:
        raise SystemExit(f"{engine} exit={proc.returncode} stderr={proc.stderr[-600:]!r}") from None
    if proc.returncode or stats["exit_code"] != 0:
        raise SystemExit(f"{engine} failed at guest line {stats['exit_code']} after {len(proc.stdout)} bytes")
    if (stats["host"] != "arm64" or stats["exceptions"] or stats["fallback"] or stats["windows"]
            or not stats["services"] or bool(stats["jit_instructions"]) != (engine == "jit")
            or bool(stats["interpreted"]) != (engine == "interp")):
        raise SystemExit(f"{engine} unexpected execution statistics {stats}")
    offset = 0
    for name, expected in panels:
        actual = proc.stdout[offset:offset + len(expected)]
        if actual != expected:
            i = next((k for k, (a, b) in enumerate(zip(actual, expected)) if a != b), len(actual))
            if name == "bottom-up":
                row, column = divmod(i, 36)
                where = f"row {8 - row}, byte {column}"
            else:
                y, x = divmod(i // 4, WIDTH)
                where = f"pixel ({x},{y}), byte {i % 4}"
            raise SystemExit(f"{engine} {name} {where}, got {actual[i:i+4].hex()} "
                             f"expected {expected[i:i+4].hex()}")
        offset += len(expected)
    if len(proc.stdout) != offset:
        raise SystemExit(f"{engine} unexpected trailing bytes")
    return stats["services"], stats["interpreted"] + stats["jit_instructions"]


def main():
    start = time.perf_counter()
    panels = reference()
    size = sum(len(data) for _, data in panels)
    elapsed = (time.perf_counter() - start) * 1000
    print(f"Drawing reference, {len(panels)} panels, {size} bytes, {elapsed:.2f} ms")
    if sys.argv[1:] == ["--reference-only"]:
        return
    if len(sys.argv) != 4:
        raise SystemExit("drawing.py RUNNER EXE SCRATCH | --reference-only")
    runner, exe, scratch = (Path(arg).resolve() for arg in sys.argv[1:])
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            env = dict(os.environ, HOME=root, CFFIXED_USER_HOME=root, TMPDIR=root)
            if engine == "interp":
                inspect(runner, exe, env)
            start = time.perf_counter()
            proc = subprocess.run([runner, "--engine", engine, "--stats", "--prefix", root, exe],
                                  capture_output=True, stdin=subprocess.DEVNULL, env=env, timeout=25)
            services, ops = verify(engine, panels, proc)
            elapsed = (time.perf_counter() - start) * 1000
            print(f"Drawing {engine} verified {size} bytes, {services} services, {ops} instructions, "
                  f"no fallback, {elapsed:.2f} ms")


if __name__ == "__main__":
    main()
