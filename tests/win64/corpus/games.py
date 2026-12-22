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
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

CASES = {
    # name: (relative exe, arguments, seconds)
    "godot-headless": ("godot/Godot_v4.3-stable_win64_console.exe", ["--headless", "--version"], 60),
    "godot-gl": ("godot/Godot_v4.3-stable_win64.exe", ["--rendering-driver", "opengl3", "--project-manager"], 90),
    # A 3D scene through the GL compatibility renderer: tests/win64/corpus/godot-glprobe.
    "godot-gl-scene": ("godot/Godot_v4.3-stable_win64.exe", ["--rendering-driver", "opengl3", "--path",
        "C:\\Apps\\godot\\glprobe", "--quit-after", "120"], 120),
    "godot-vulkan": ("godot/Godot_v4.3-stable_win64.exe", ["--rendering-driver", "vulkan", "--project-manager"], 90),
    "godot-d3d12": ("godot/Godot_v4.3-stable_win64.exe", ["--rendering-driver", "d3d12", "--project-manager"], 90),
    "gzdoom-gl": ("gzdoom/gzdoom.exe", ["-iwad", "freedoom1.wad", "+vid_preferbackend", "0", "-nosound"], 90),
    "gzdoom-vulkan": ("gzdoom/gzdoom.exe", ["-iwad", "freedoom1.wad", "+vid_preferbackend", "1", "-nosound"], 90),
    "chocolate-doom": ("chocolate-doom/chocolate-doom.exe", ["-iwad", "freedoom1.wad", "-nosound", "-nomusic", "-window"], 60),
    "ddnet": ("ddnet/DDNet.exe", [], 90),
    "openttd-gdi": ("openttd/openttd.exe", ["-v", "win32", "-s", "null", "-m", "null"], 90),
    "openttd-gl": ("openttd/openttd.exe", ["-v", "win32-opengl", "-s", "null", "-m", "null"], 90),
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


# Programs that end themselves get no scripted close.
SELF_QUITTING = {"godot-gl-scene", "godot-headless", "blender-version", "blender-cycles"}


def frame_summary(directory):
    """Size and dominant colors of the last captured frame (PPM)."""
    frames = sorted(Path(directory).glob("*.ppm"))
    if not frames:
        return None
    data = frames[-1].read_bytes()
    header, rest = data.split(b"\n", 1)
    dims, rest = rest.split(b"\n", 1)
    _, pixels = rest.split(b"\n", 1)
    width, height = map(int, dims.split())
    counts = {}
    for i in range(0, len(pixels), 3):
        key = pixels[i:i + 3]
        counts[key] = counts.get(key, 0) + 1
    total = width * height
    top = sorted(counts.items(), key=lambda kv: -kv[1])[:3]
    return {"file": frames[-1].name, "size": [width, height], "colors": len(counts),
            "top": [["#" + k.hex(), round(v / total, 3)] for k, v in top]}


def run(runner, prefix, name, trace):
    exe, args, limit = CASES[name]
    if name == "godot-gl-scene":
        probe = Path(prefix) / "Apps" / "godot" / "glprobe"
        probe.mkdir(parents=True, exist_ok=True)
        for item in (Path(__file__).parent / "godot-glprobe").iterdir():
            shutil.copy(item, probe / item.name)
    with tempfile.TemporaryDirectory() as scratch:
        events = Path(scratch) / "events"
        events.write_text("main close\n")
        capture = Path(scratch) / "frames"
        capture.mkdir()
        cmd = [runner, "--engine", "jit", "--stats", "--prefix", prefix, "--cwd",
               "C:\\Apps\\" + exe.split("/")[0]]
        if name not in SELF_QUITTING:
            cmd += ["--events", str(events)]
        if trace:
            cmd.append("--trace")
        cmd += [str(Path(prefix) / "Apps" / exe), *args]
        start = time.time()
        try:
            limit = int(os.environ.get("GAMES_LIMIT", limit))
            env = dict(os.environ, TRANSMUTE_CAPTURE_DIR=str(capture))
            proc = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, timeout=limit, env=env)
            code, out, err = proc.returncode, proc.stdout, proc.stderr
        except subprocess.TimeoutExpired as e:
            code, out, err = "timeout", e.stdout or b"", e.stderr or b""
        elapsed = time.time() - start
        frame = frame_summary(capture)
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
            "services": stats.get("services"), "windows": stats.get("windows"), "frame": frame,
            "stdout": out.decode("utf-8", "replace")[-300:]}


def main():
    runner, prefix = sys.argv[1], os.path.abspath(sys.argv[2])
    names = sys.argv[3:] or list(CASES)
    trace = os.environ.get("GAMES_TRACE") == "1"
    for name in names:
        print(json.dumps(run(runner, prefix, name, trace)), flush=True)


if __name__ == "__main__":
    main()
