"""Run the Windows examples, including a real compiler under translation."""
import argparse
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

from examples import CORE, LIBS, VERSION, compile_flags


def screenshot(raw, path):
    """Encode an OpenGL bottom-up RGBA readback as a lossless PNG."""
    w, h = struct.unpack_from("<II", raw)
    if not (100 <= w <= 8192 and 100 <= h <= 8192 and len(raw) == 8 + w*h*4):
        raise ValueError(f"invalid readback {w}x{h}")
    pixels = memoryview(raw)[8:]
    colors = set(pixels.cast("I"))
    if len(colors) < 16:
        raise ValueError(f"only {len(colors)} colors in the frame")

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    stride = w*4
    data = b"".join(b"\0" + pixels[i:i+stride] for i in range(len(pixels)-stride, -1, -stride))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(data)) + chunk(b"IEND", b""))
    return f"{w}x{h}, {len(colors)} colors"


def check_output(backend, stdout, folder, report):
    if backend == "null":
        expected = [f"NewFrame() {n}" for n in range(20)] + ["DestroyContext()"]
        if stdout.splitlines() != expected:
            raise ValueError("unexpected null frame sequence")
        return "20 frames"
    frames = re.findall(r"^frame=(\d+) vertices=(\d+) indices=(\d+)$", stdout, re.M)
    if [n for n, _, _ in frames] != list("1234") or any(not int(v) or not int(i) for _, v, i in frames):
        raise ValueError("expected four nonempty frames")
    result = f"4 frames, {frames[-1][1]} vertices, {frames[-1][2]} indices"
    if backend.startswith("opengl"):
        result += ", " + screenshot((folder / "frame.rgba").read_bytes(), report.with_suffix(".png"))
    return result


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
        try:
            detail = run()
            status = "ok"
        except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as err:
            status, detail = "failed", str(err)[:550]
        rows.append(dict(name=name, status=status, detail=detail, seconds=round(time.monotonic()-started, 2)))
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
            raise RuntimeError(f"exit {proc.returncode} {out[-140:]} {err[:350]}")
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
            return check_output(backend, out, work, results / name)

    def compiler():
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
            entry = "examples/example_null/main.cpp"
            flags = (compile_flags(src) + ["-c", src / entry] if fx else
                     ["-std=c++17", "-DNDEBUG", "-O1", "-I", "imgui", "-I", "imgui/backends",
                      "-c", "imgui/" + entry])
            invoke("clang", clang, [*flags, "-o", "guest.o"], work, prefix, timeout=240)
            obj = work / "guest.o"
            data = obj.read_bytes()
            if len(data) < 20 or data[:2] != (b"\x64\xaa" if fx else b"\x64\x86"):
                raise ValueError("wrong COFF architecture")
            same = data == (target / "example_null.o").read_bytes()
            cxx = args.toolchain.resolve() / "bin" / (f"{arch}-w64-mingw32-clang++" + (".exe" if os.name == "nt" else ""))
            exe = target / "example_guest_clang.exe"
            subprocess.run([cxx, "-static", *(target / (n+".o") for n in CORE), obj,
                            "-lgdi32", "-limm32", "-o", exe], check=True)
            ran = example("clang-linked", "null", exe)
            return f"{len(data)} bytes COFF, byte-identical={same}, linked and ran {ran}"

    if args.guest_toolchain:
        check("clang", compiler)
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
    parser.add_argument("--backends", nargs="+", choices=LIBS, default=list(LIBS))
    args = parser.parse_args()
    if args.guest_toolchain and not args.toolchain:
        parser.error("--guest-toolchain requires --toolchain")
    raise SystemExit(main(args))
