"""Run the graphics/games corpus offscreen and report how far each program gets.

Usage: python3 -B tests/win64/corpus/games.py RUNNER PREFIX [NAME...]

PREFIX must contain Apps/<name> as prepared by
`scripts/win64/fetch-games.sh --prefix PREFIX`. Each case runs with a time
limit and a scripted close. The report lists the exit status, the first
unimplemented service or fault, the graphics API the program chose (from
the services it called) and the number of frames it presented.
"""
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

CASES = {
    # name: (relative exe, arguments, seconds)
    "godot-headless": ("godot/Godot_v4.3-stable_win64_console.exe", ["--headless", "--version"], 60),
    "godot-gl": ("godot/Godot_v4.3-stable_win64.exe", ["--rendering-driver", "opengl3", "--project-manager"], 90),
    "godot-vulkan": ("godot/Godot_v4.3-stable_win64.exe", ["--rendering-driver", "vulkan", "--project-manager"], 90),
    "godot-d3d12": ("godot/Godot_v4.3-stable_win64.exe", ["--rendering-driver", "d3d12", "--project-manager"], 90),
    "gzdoom-gl": ("gzdoom/gzdoom.exe", ["-iwad", "freedoom1.wad", "+vid_preferbackend", "0", "-nosound"], 90),
    "gzdoom-vulkan": ("gzdoom/gzdoom.exe", ["-iwad", "freedoom1.wad", "+vid_preferbackend", "1", "-nosound"], 90),
    "chocolate-doom": ("chocolate-doom/chocolate-doom.exe", ["-iwad", "freedoom1.wad", "-nosound", "-nomusic", "-window"], 60),
    "ddnet": ("ddnet/DDNet.exe", [], 90),
    "openttd-gdi": ("openttd/openttd.exe", ["-v", "win32", "-s", "null", "-m", "null"], 90),
    "openttd-gl": ("openttd/openttd.exe", ["-v", "win32:opengl", "-s", "null", "-m", "null"], 90),
    "blender-version": ("blender/blender.exe", ["--version"], 60),
    "blender-cycles": ("blender/blender.exe", ["--background", "--factory-startup", "--python-expr",
        "import bpy;s=bpy.context.scene;s.render.engine='CYCLES';s.cycles.device='CPU';"
        "s.cycles.samples=4;s.render.resolution_x=64;s.render.resolution_y=48;"
        "s.render.filepath='C:/Temp/cycles.png';bpy.ops.render.render(write_still=True)"], 300),
}

API_MARKERS = [
    ("vulkan", re.compile(r"^vulkan-1\.dll!", re.M)),
    ("d3d12", re.compile(r"^d3d12\.dll!", re.M)),
    ("d3d11", re.compile(r"^d3d11\.dll!", re.M)),
    ("d3d9", re.compile(r"^d3d9\.dll!", re.M)),
    ("opengl-core", re.compile(r"wglCreateContextAttribsARB", re.M)),
    ("opengl", re.compile(r"^opengl32\.dll!wglCreateContext", re.M)),
    ("gdi", re.compile(r"^gdi32\.dll!(BitBlt|StretchDIBits|SetDIBitsToDevice)", re.M)),
]


def run(runner, prefix, name, trace):
    exe, args, limit = CASES[name]
    with tempfile.TemporaryDirectory() as scratch:
        events = Path(scratch) / "events"
        events.write_text("main close\n")
        cmd = [runner, "--engine", "jit", "--stats", "--prefix", prefix, "--cwd",
               "C:\\Apps\\" + exe.split("/")[0], "--events", str(events)]
        if trace:
            cmd.append("--trace")
        cmd += [str(Path(prefix) / "Apps" / exe), *args]
        start = time.time()
        try:
            limit = int(os.environ.get("GAMES_LIMIT", limit))
            proc = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, timeout=limit)
            code, out, err = proc.returncode, proc.stdout, proc.stderr
        except subprocess.TimeoutExpired as e:
            code, out, err = "timeout", e.stdout or b"", e.stderr or b""
        elapsed = time.time() - start
    text = err.decode("utf-8", "replace")
    # The runner reports the stopping reason on the last line before stats.
    lines = [l for l in text.splitlines() if l.strip() and not l.startswith('{"host"')]
    first = next((l for l in lines if "transmute-win64:" in l), lines[-1] if lines else "").strip()[:240]
    apis = [api for api, pattern in API_MARKERS if pattern.search(text)]
    stats = {}
    for line in text.splitlines():
        if line.startswith('{"host"'):
            try:
                stats = json.loads(line)
            except ValueError:
                pass
    return {"name": name, "code": code, "seconds": round(elapsed, 1), "first": first, "apis": apis,
            "presents": stats.get("presents", stats.get("gpu_presents")),
            "services": stats.get("services"), "windows": stats.get("windows"),
            "stdout": out.decode("utf-8", "replace")[-300:]}


def main():
    runner, prefix = sys.argv[1], os.path.abspath(sys.argv[2])
    names = sys.argv[3:] or list(CASES)
    trace = os.environ.get("GAMES_TRACE") == "1"
    for name in names:
        print(json.dumps(run(runner, prefix, name, trace)), flush=True)


if __name__ == "__main__":
    main()
