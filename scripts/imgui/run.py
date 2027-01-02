"""Run the Windows examples, including a real compiler under translation."""
import argparse
import array
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import time
import zlib

from examples import CORE, DEFAULT, LIBS, VERSION, compile_flags

READBACK = ("opengl2", "opengl3", "dx9", "dx9on12", "dx10", "dx11", "dx12", "vulkan")
CLEAR_RGB = (115, 140, 153)
CLEAR_TOLERANCE = 4
FX_STATS_PREFIXES = (
    '{"host":',
    "transmute-fx stats:",
    "transmute-fx cache:",
    "transmute-fx time:",
    "transmute-fx startup:",
    "transmute-fx aot:",
    "transmute-fx tier:",
    "transmute-fx exits:",
    "transmute-fx exit:",
)


def decode_png(data):
    """Decode an RGBA PNG written by screenshot() into (width, height, top-down bytes)."""
    if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("invalid PNG signature")
    pos = 8
    w = h = 0
    idat = bytearray()
    while pos + 12 <= len(data):
        length = struct.unpack_from(">I", data, pos)[0]
        tag = data[pos + 4:pos + 8]
        body_end = pos + 8 + length
        if body_end + 4 > len(data):
            raise ValueError("truncated PNG chunk")
        body = data[pos + 8:body_end]
        pos = body_end + 4
        if tag == b"IHDR":
            w, h, depth, color_type, comp, filt, interlace = struct.unpack_from(">IIBBBBB", body)
            if (depth, color_type, comp, filt, interlace) != (8, 6, 0, 0, 0):
                raise ValueError(f"unsupported PNG format {(depth, color_type, comp, filt, interlace)}")
        elif tag == b"IDAT":
            idat.extend(body)
        elif tag == b"IEND":
            break
    raw = zlib.decompress(bytes(idat))
    row_stride = 1 + w * 4
    if w <= 0 or h <= 0 or len(raw) != h * row_stride:
        raise ValueError(f"invalid PNG payload for {w}x{h}")
    out = bytearray(w * h * 4)
    dst_stride = w * 4
    for y in range(h):
        if raw[y * row_stride] != 0:
            raise ValueError("unsupported PNG row filter")
        out[y * dst_stride:(y + 1) * dst_stride] = raw[y * row_stride + 1:(y + 1) * row_stride]
    return w, h, bytes(out)


def compare_pngs(ref_path, actual_path):
    """Verify byte-identical PNG output, reporting concrete pixel diffs on mismatch."""
    ref_bytes = ref_path.read_bytes()
    actual_bytes = actual_path.read_bytes()
    if ref_bytes == actual_bytes:
        return
    rw, rh, rpix = decode_png(ref_bytes)
    aw, ah, apix = decode_png(actual_bytes)
    if (rw, rh) != (aw, ah):
        raise ValueError(f"rendered size {aw}x{ah} differs from native x64 {rw}x{rh}")
    r32 = array.array("I")
    a32 = array.array("I")
    r32.frombytes(rpix)
    a32.frombytes(apix)
    diff_pixels = 0
    max_delta = 0
    for i, (rp, ap) in enumerate(zip(r32, a32)):
        if rp != ap:
            diff_pixels += 1
            base = i * 4
            for c in range(4):
                d = abs(rpix[base + c] - apix[base + c])
                if d > max_delta:
                    max_delta = d
    if diff_pixels == 0:
        raise ValueError("rendered PNG encoding differs from native x64 despite identical pixels")
    raise ValueError(
        f"rendered pixels differ from native x64 ({diff_pixels}/{rw * rh} pixels, max channel delta {max_delta})"
    )


def validate_frame(w, h, pixels):
    """Validate rendered frame color diversity, clear color, channel order, and orientation."""
    arr = array.array("I")
    arr.frombytes(pixels)
    colors = set(arr)
    if len(colors) < 16:
        raise ValueError(f"only {len(colors)} colors in the frame")

    # Framebuffers are stored bottom-up in frame.rgba: row h-1 is screen top, row 0 is screen bottom.
    top_left = arr[(h - 1) * w]
    bottom_left = arr[0]
    for label, px in (("top-left", top_left), ("bottom-left", bottom_left)):
        r, g, b, a = px & 0xff, (px >> 8) & 0xff, (px >> 16) & 0xff, (px >> 24) & 0xff
        if a != 255:
            raise ValueError(f"{label} background alpha is {a}, expected 255")
        if any(abs(actual - expected) > CLEAR_TOLERANCE for actual, expected in zip((r, g, b), CLEAR_RGB)):
            raise ValueError(
                f"{label} background color ({r}, {g}, {b}) does not match expected clear color {CLEAR_RGB}"
            )

    bg = bottom_left
    hw, hh = w // 2, h // 2
    # Bottom-up rows [0, hh) are the lower half of the screen; [hh, h) are the upper half.
    bl_bg = br_bg = tl_bg = tr_bg = 0
    for y in range(hh):
        base = y * w
        bl_bg += arr[base:base + hw].count(bg)
        br_bg += arr[base + hw:base + w].count(bg)
    for y in range(hh, h):
        base = y * w
        tl_bg += arr[base:base + hw].count(bg)
        tr_bg += arr[base + hw:base + w].count(bg)

    bottom_rows = hh
    top_rows = h - hh
    right_cols = w - hw
    bl_non_bg = 1.0 - bl_bg / (bottom_rows * hw)
    br_non_bg = 1.0 - br_bg / (bottom_rows * right_cols)
    tl_non_bg = 1.0 - tl_bg / (top_rows * hw)
    tr_non_bg = 1.0 - tr_bg / (top_rows * right_cols)
    total_non_bg = 1.0 - (bl_bg + br_bg + tl_bg + tr_bg) / (w * h)

    if not (0.10 <= total_non_bg <= 0.90):
        raise ValueError(f"unexpected UI coverage {total_non_bg:.3f} (expected 0.10..0.90)")
    if tl_non_bg < 0.05 or tr_non_bg < 0.20 or br_non_bg < 0.20 or bl_non_bg > 0.05:
        raise ValueError(
            f"unexpected UI layout/orientation (non-bg TL={tl_non_bg:.3f} TR={tr_non_bg:.3f} "
            f"BL={bl_non_bg:.3f} BR={br_non_bg:.3f})"
        )
    return len(colors)


def screenshot(raw, path):
    """Validate and encode a bottom-up RGBA readback as a lossless PNG."""
    if len(raw) < 8:
        raise ValueError(f"truncated readback ({len(raw)} bytes)")
    w, h = struct.unpack_from("<II", raw)
    if not (100 <= w <= 8192 and 100 <= h <= 8192 and len(raw) == 8 + w * h * 4):
        raise ValueError(f"invalid readback {w}x{h} ({len(raw)} bytes)")
    pixels = memoryview(raw)[8:]
    color_count = validate_frame(w, h, pixels)

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    stride = w * 4
    data = b"".join(b"\0" + pixels[i:i + stride] for i in range(len(pixels) - stride, -1, -stride))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(data)) + chunk(b"IEND", b""))
    return f"{w}x{h}, {color_count} colors"


def check_output(backend, stdout, folder, report):
    if backend == "null":
        expected = [f"NewFrame() {n}" for n in range(20)] + ["DestroyContext()"]
        if stdout.splitlines() != expected:
            raise ValueError("unexpected null frame sequence")
        return "20 frames"
    lines = stdout.splitlines()
    markers = ("startup", "device ready", "backends ready")
    pos = -1
    for marker in markers:
        try:
            idx = lines.index(marker, pos + 1)
        except ValueError as err:
            raise ValueError(f"missing lifecycle marker {marker!r}") from err
        pos = idx
    frames = re.findall(r"^frame=(\d+) vertices=(\d+) indices=(\d+)$", stdout, re.M)
    if [n for n, _, _ in frames] != list("1234") or any(not int(v) or not int(i) for _, v, i in frames):
        raise ValueError("expected four nonempty frames")
    result = f"4 frames, {frames[-1][1]} vertices, {frames[-1][2]} indices"
    if backend in READBACK:
        result += ", " + screenshot((folder / "frame.rgba").read_bytes(), report.with_suffix(".png"))
    return result


def filter_stderr_diagnostics(stderr_text):
    return "\n".join(line for line in stderr_text.splitlines() if not line.startswith(FX_STATS_PREFIXES))


def main(args):
    root = args.root.resolve()
    fx = args.fx is not None
    runner = (args.fx or args.win64).resolve()
    arch = "aarch64" if fx else "x86_64"
    target = root / arch
    results = root / "reports" / ("fx" if fx else "win64")
    results.mkdir(parents=True, exist_ok=True)
    rows = []

    def check(name, run):
        started = time.monotonic()
        for suffix in (".png", ".log"):
            (results / (name + suffix)).unlink(missing_ok=True)
        try:
            detail = run()
            status = "ok"
        except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as err:
            status, detail = "failed", str(err)[:800]
        rows.append(dict(name=name, status=status, detail=detail, seconds=round(time.monotonic() - started, 2)))
        print(f"{name}: {status} {detail} ({rows[-1]['seconds']}s)", flush=True)
        (results / "summary.json").write_text(json.dumps(rows, indent=2) + "\n")

    def invoke(name, exe, arguments, cwd, prefix=None, native=False, timeout=90):
        cmd = []
        if not native:
            cmd = ([runner, "--cache-dir", root / "cache", "--profile", "--"] if fx else
                   [runner, "--engine", "jit", "--prefix", prefix, "--cwd", r"C:\Work", "--stats"])
        proc = subprocess.run([*cmd, exe, *arguments], cwd=cwd, stdin=subprocess.DEVNULL, capture_output=True,
                              timeout=timeout, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        out = proc.stdout.decode(errors="replace").replace("\r\n", "\n")
        err = proc.stderr.decode(errors="replace")
        (results / (name + ".log")).write_text(out + "\n" + err, encoding="utf-8")
        if proc.returncode:
            diagnostic = filter_stderr_diagnostics(err).strip()
            raise RuntimeError(f"exit {proc.returncode} {out.strip()[-400:]} {diagnostic[-350:]}")
        return out

    def workdir(prefix):
        if not fx:
            subprocess.run([runner, "--prefix", prefix, "--prefix-init"], check=True, capture_output=True)
        work = prefix / "Work"
        work.mkdir(parents=True, exist_ok=True)
        return work

    def example(name, backend, exe, native=False):
        with tempfile.TemporaryDirectory(dir=root) as td:
            prefix = Path(td).resolve() / "prefix"
            work = workdir(prefix)
            out = invoke(name, exe, ["--smoke"], work, prefix, native)
            detail = check_output(backend, out, work, results / name)
            if fx and not native and backend in READBACK:
                reference = results / f"native-{backend}.png"
                if not reference.exists():
                    raise ValueError("no native readback for comparison")
                compare_pngs(reference, results / f"{name}.png")
                detail += ", matches native x64"
            return detail

    def compiler(backend):
        # Use the actual compiler binary. clang++.exe in LLVM-MinGW is a launcher.
        with tempfile.TemporaryDirectory(dir=root) as td:
            prefix = Path(td).resolve() / "prefix"
            work = workdir(prefix)
            src = root / f"imgui-{VERSION}"
            guest = args.guest_toolchain.resolve()
            if not fx:
                shutil.copytree(guest, prefix / "LLVM")
                guest = prefix / "LLVM"
                shutil.copytree(src, work / "imgui")
            clang = guest / "bin/clang-23.exe"
            include = src if fx else Path("imgui")
            native = [target / (n + ".o") for n in CORE]
            if backend == "null":
                units = {"example_null": include / "examples/example_null/main.cpp"}
            else:
                # Exercise a whole application through the translated compiler,
                # including both Win32 and D3D headers and the full demo UI.
                native = []
                units = {n: include / (n + ".cpp") for n in CORE}
                for n in ("imgui_impl_win32", "imgui_impl_dx9"):
                    units[n] = include / "backends" / (n + ".cpp")
                shutil.copyfile(target / "example_dx9.cpp", work / "example_dx9.cpp")
                units["example_dx9"] = Path("example_dx9.cpp")
            objects = []
            same = total = 0
            for name, file in units.items():
                obj = work / (name + ".o")
                invoke("clang-" + name, clang, [*compile_flags(include), "-c", file, "-o", obj.name],
                       work, prefix, timeout=300)
                data = obj.read_bytes()
                if len(data) < 20 or data[:2] != (b"\x64\xaa" if fx else b"\x64\x86"):
                    raise ValueError(f"{name} has wrong COFF architecture")
                exact = data == (target / obj.name).read_bytes()
                print(f"Translated Clang: {obj.name} {len(data)} B, byte-identical={exact}", flush=True)
                same += exact
                total += len(data)
                objects.append(obj)
            cxx = args.toolchain.resolve() / "bin" / (f"{arch}-w64-mingw32-clang++" + (".exe" if os.name == "nt" else ""))
            exe = target / f"example_guest_clang_{backend}.exe"
            subprocess.run([cxx, "-static", *native, *objects, "-lgdi32", "-limm32", "-ldwmapi",
                            *("-l" + lib for lib in LIBS[backend]), "-o", exe], check=True)
            ran = example("clang-linked-" + backend, backend, exe)
            return f"{total} bytes COFF, {same}/{len(units)} byte-identical, linked and ran {ran}"

    if args.guest_toolchain:
        check("clang", lambda: compiler("null"))
        if not fx and "dx9" in args.backends:
            check("clang-dx9", lambda: compiler("dx9"))
    for b in args.backends:
        if fx:
            check("native-" + b, lambda: example("native-" + b, b, root / "x86_64" / f"example_{b}.exe", True))
        check(b, lambda: example(b, b, target / f"example_{b}.exe"))
    return int(any(row["status"] != "ok" for row in rows))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--fx", type=Path)
    mode.add_argument("--win64", type=Path)
    parser.add_argument("--toolchain", type=Path, help="native LLVM-MinGW root for linking")
    parser.add_argument("--guest-toolchain", type=Path, help="Windows LLVM-MinGW root for translated compilation")
    parser.add_argument("--backends", nargs="+", choices=LIBS, default=DEFAULT)
    args = parser.parse_args()
    if args.guest_toolchain and not args.toolchain:
        parser.error("--guest-toolchain requires --toolchain")
    raise SystemExit(main(args))
