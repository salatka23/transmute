"""Run unmodified desktop programs offscreen and report how far each gets.

Usage: python3 -B tests/win64/corpus/apps.py RUNNER PREFIX [NAME...]

The programs come from the ignored artifacts/win64/{census,survey2,survey}
directories (see scripts/win64/fetch-survey.sh). Each one is cloned into
PREFIX/Apps/<dir> on first use, started with a time limit and, for GUI
programs, a scripted close of the main window. One JSON line per program
reports the exit status, the first unimplemented service, fault or
GetProcAddress miss, and the window, paint and present counts.

APPS_TRACE=1 adds --trace (needed for GetProcAddress misses); APPS_LIMIT
overrides the per-program time limit.
"""
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
ART = ROOT / "artifacts" / "win64"

# name: (source directory under artifacts/win64, exe relative to it, args, seconds, gui)
CASES = {
    "winmerge": ("survey2/winmerge/WinMerge", "WinMergeU.exe", [], 60, True),
    "doublecmd": ("survey2/doublecmd/doublecmd", "doublecmd.exe", [], 60, True),
    "everything": ("survey2/everything", "everything.exe", [], 40, True),
    "putty": ("survey2/dl", "putty.exe", [], 40, True),
    "sumatra": ("survey2/sumatra", "SumatraPDF-3.5.2-64.exe", [], 60, True),
    "npp": ("survey2/npp", "notepad++.exe", [], 60, True),
    "keepassxc": ("census/keepassxc/KeePassXC-2.7.9-Win64", "KeePassXC.exe", [], 90, True),
    "keepassxc-cli": ("census/keepassxc/KeePassXC-2.7.9-Win64", "keepassxc-cli.exe", ["--version"], 60, False),
    "audacity": ("census/audacity/audacity-win-3.7.1-64bit", "Audacity.exe", [], 90, True),
    "ahk": ("census/ahk", "AutoHotkey64.exe", ["/ErrorStdOut", "C:\\Temp\\hello.ahk"], 40, False),
    "vlc": ("census/vlc/vlc-3.0.21", "vlc.exe", ["-I", "dummy", "--no-video", "vlc://quit"], 60, False),
    "vlc-version": ("census/vlc/vlc-3.0.21", "vlc.exe", ["--version"], 60, False),
    "nvim": ("census/nvim/nvim-win64", "bin/nvim.exe", ["--headless", "--clean", "+qa"], 60, False),
    "nvim-version": ("census/nvim/nvim-win64", "bin/nvim.exe", ["--version"], 60, False),
    "rufus": ("census/rufus", "rufus.exe", [], 40, True),
    "godot-console": ("census/godot", "Godot_v4.3-stable_win64_console.exe", ["--headless", "--version"], 60, False),
}

def add_survey_cases():
    """The second batch in fetch-survey.sh (never run before this branch)."""
    py = ("import sys,hashlib,json,sqlite3,zlib;"
          "print(sys.version_info[:2],hashlib.sha256(b'x').hexdigest()[:8],"
          "json.dumps({'a':[1,2]}),sqlite3.sqlite_version_info[0],len(zlib.compress(b'a'*999)))")
    doom = ["-iwad", "freedoom1.wad", "-nosound", "-width", "640", "-height", "480", "-warp", "1", "1",
            "+vid_renderer", "0", "+vid_forceddraw", "1"]
    FFMPEG = "survey/ffmpeg/ffmpeg-9.1-essentials_build"
    extra = {
        # name: (dir, exe, args, seconds, gui)
        "pandoc": ("survey/pandoc/pandoc-3.6", "pandoc.exe", ["--version"], 60, False),
        "pandoc-md": ("survey/pandoc/pandoc-3.6", "pandoc.exe", ["-f", "markdown", "-t", "html", "C:\\Temp\\in.md"], 90, False),
        "git": ("survey/mingit", "cmd/git.exe", ["--version"], 60, False),
        "git-init": ("survey/mingit", "cmd/git.exe", ["init", "-q", "C:\\Temp\\repo"], 60, False),
        "ninja": ("survey/ninja", "ninja.exe", ["--version"], 30, False),
        "cmake": ("survey/cmake/cmake-3.31.2-windows-x86_64", "bin/cmake.exe", ["--version"], 60, False),
        "cmake-e": ("survey/cmake/cmake-3.31.2-windows-x86_64", "bin/cmake.exe", ["-E", "sha256sum", "C:\\Temp\\in.md"], 60, False),
        "gh": ("survey/gh", "bin/gh.exe", ["--version"], 60, False),
        # DirectDraw presentation: windowed, fullscreen with a palette and flips, and from a video thread.
        "gzdoom-ddraw": ("survey/gzdoom", "gzdoom.exe", [*doom, "+fullscreen", "0"], 120, False),
        "gzdoom-ddraw-full": ("survey/gzdoom", "gzdoom.exe", [*doom, "+fullscreen", "1"], 120, False),
        "vlc-ddraw": ("census/vlc/vlc-3.0.21", "vlc.exe", ["-I", "dummy", "--dummy-quiet", "--no-audio", "--vout",
            "directdraw", "--play-and-exit", "C:\\Temp\\bars.y4m", "vlc://quit"], 90, False),
        "hugo": ("survey/hugo", "hugo.exe", ["version"], 60, False),
        "dot": ("survey/graphviz/Graphviz-12.2.1-win64", "bin/dot.exe", ["-Tsvg", "C:\\Temp\\g.dot"], 60, False),
        "python313": ("survey/python313", "python.exe", ["-c", py], 60, False),
        "notepad4": ("survey/notepad4", "Notepad4.exe", [], 40, True),
        "mpchc": ("survey/mpchc", "mpc-hc64.exe", [], 60, True),
        # Plays a file through its DirectShow filters and leaves at the end.
        "mpchc-play": ("survey/mpchc", "mpc-hc64.exe", ["C:\\Temp\\in.avi", "/play", "/close"], 90, True),
        # Sound through waveOut and through WASAPI. out123 takes the file for
        # raw samples, its header included.
        "out123-wave": ("survey/mpg123/mpg123-1.32.10-x86-64", "out123.exe", ["-q", "-o", "win32", "C:\\Temp\\in.wav"], 30, False),
        "out123-wasapi": ("survey/mpg123/mpg123-1.32.10-x86-64", "out123.exe", ["-q", "-o", "win32_wasapi", "C:\\Temp\\in.wav"], 30, False),
        "openmpt": ("survey/openmpt", "OpenMPT.exe", [], 60, True),
        "openmpt-play": ("survey/openmpt", "OpenMPT.exe",
                         ["C:\\Apps\\survey_openmpt\\ExampleSongs\\LPChip - Voyage Home.mptm"], 90, True),
        "virtualdub": ("survey/virtualdub", "Veedub64.exe", [], 60, True),
        # Compresses sound and video, then opens the result and decodes it.
        "virtualdub-job": ("survey/virtualdub", "Veedub64.exe", ["/s", "C:\\Temp\\job.vdscript", "/x"], 60, False),
        "sqlitebrowser": ("survey/sqlitebrowser", "DB Browser for SQLite.exe", [], 90, True),
        "ditto": ("survey/ditto/Ditto", "Ditto.exe", [], 40, True),
        "sqlite3": ("census/sqlite", "sqlite3.exe", ["-version"], 30, False),
        # Text through GDI and through DirectWrite with Direct2D, and an image
        # viewer that draws its own panels with GDI and GDI+.
        "scite": ("survey/scite/wscite", "SciTE.exe", ["-technology=0", "C:\\Temp\\in.cpp"], 40, True),
        "scite-dwrite": ("survey/scite/wscite", "SciTE.exe", ["-technology=1", "C:\\Temp\\in.cpp"], 40, True),
        "jpegview": ("survey/jpegview/JPEGView64", "JPEGView.exe",
                     ["C:\\Apps\\survey_jpegview_JPEGView64\\NavPanel.png"], 40, True),
        # Qt GUIs whose event loops run on more than one thread.
        "vlc-qt": ("census/vlc/vlc-3.0.21", "vlc.exe", ["--no-qt-privacy-ask", "--no-video"], 90, True),
        "qview": ("survey/qview/qView", "qView.exe", [], 90, True),
        "flameshot": ("survey/flameshot/flameshot-15.0.0-win64", "bin/flameshot.exe", ["config"], 90, True),
        "copyq": ("survey/copyq/copyq-17.0.0", "copyq.exe", [], 90, False),
        # Encoders: their own codecs, and the H.264 encoder of Media Foundation.
        "ffmpeg-encode": (FFMPEG, "bin/ffmpeg.exe", ["-v", "error", "-y", "-i", "C:\\Temp\\in.avi", "-c:v", "libx264", "-c:a", "aac",
                                                     "C:\\Temp\\ffmpeg.mp4"], 90, False),
        "ffmpeg-mf": (FFMPEG, "bin/ffmpeg.exe", ["-v", "error", "-y", "-i", "C:\\Temp\\in.avi", "-vf", "scale=320:240", "-c:v", "h264_mf",
                                                 "-c:a", "aac_mf", "-ar", "44100", "C:\\Temp\\mf.mp4"], 90, False),
        "handbrake-encode": ("survey/handbrake", "HandBrakeCLI.exe", ["-i", "C:\\Temp\\in.avi", "-o", "C:\\Temp\\handbrake.mkv",
                                                                      "-e", "x264", "-E", "av_aac"], 120, False),
        # Players: SDL, Direct3D 9 with WASAPI, and VLC's own choice of outputs.
        "ffplay": (FFMPEG, "bin/ffplay.exe", ["-v", "error", "-autoexit", "C:\\Temp\\in.avi"], 90, False),
        "mpv-play": ("survey/mpv", "mpv.exe", ["--no-config", "--vo=direct3d", "--ao=wasapi", "C:\\Temp\\in.avi"], 90, False),
        "mpv-exclusive": ("survey/mpv", "mpv.exe", ["--no-config", "--vo=direct3d", "--ao=wasapi", "--audio-exclusive=yes",
                                                    "C:\\Temp\\in.avi"], 90, False),
        "vlc-play": ("survey/vlc/vlc-3.0.24", "vlc.exe", ["--no-qt-privacy-ask", "--play-and-exit", "C:\\Temp\\in.avi"], 120, False),
        # Games and emulators.
        "dosboxx": ("survey/dosboxx", "bin/x64/Release SDL2/dosbox-x.exe", ["-fastlaunch", "-set", "sdl output=surface", "-c", "mount c c:\\temp",
                    "-c", "c:", "-c", "echo hello from DOS > dos.txt", "-c", "exit"], 90, False),
        "scummvm-lure": ("survey/scummvm/scummvm-2026.4.0-win32-x86_64", "scummvm.exe", ["--no-fullscreen",
                         "--path=C:\\Apps\\survey_scummvm_scummvm-2026.4.0-win32-x86_64\\lure", "--auto-detect"], 90, True),
        "chocolate-doom": ("survey/cdoom", "chocolate-doom.exe", ["-iwad", "freedoom1.wad", "-window", "-warp", "1", "1"], 90, True),
        "openttd": ("survey/ottd/openttd-16.0-windows-win64", "openttd.exe", ["-r", "640x480", "-m", "win32", "-M", "OpenMSX"], 120, True),
    }
    for name, case in extra.items():
        CASES.setdefault(name, case)

add_survey_cases()

UNIMPL = re.compile(r"(unsupported service|unimplemented|unresolved|failed service|fault|"
                    r"GetProcAddress miss|cannot load|rejected|not found|transmute-win64:)", re.I)


def prepare(runner, prefix, name):
    src, exe, *_ = CASES[name]
    source = ART / src
    if not (source / exe).exists():
        return None
    dest = Path(prefix) / "Apps" / src.replace("/", "_")
    # The programs are copied in before the first run, so the runner does not
    # see a new prefix. Give it the folders every Windows installation has.
    if not (Path(prefix) / "Users").exists():
        subprocess.run([runner, "--prefix", prefix, "--prefix-init"], check=True)
    if not dest.exists():
        dest.parent.mkdir(parents=True, exist_ok=True)
        # APFS clone: cheap, and the guest may write next to its executable.
        if subprocess.run(["cp", "-cR", str(source.resolve()), str(dest)]).returncode != 0:
            shutil.copytree(source, dest, symlinks=True)
    return dest


# Input files some programs need, written into the prefix before they run.
MARKDOWN = "# Title\n\nSome *emphasis* and a [link](http://example.com).\n\n- one\n- two\n"
# Eight seconds of two-tone 4:2:0 video whose samples are all ASCII.
VIDEO = "YUV4MPEG2 W160 H120 F10:1 Ip A1:1 C420jpeg\n" + 80 * (
    "FRAME\n" + "Q" * 9600 + "(" * 9600 + "Z" * 2400 + "n" * 2400 + "p" * 2400 + "P" * 2400)


def avi():
    """One second of 64x48 RGB video at 15 frames a second with a 441 Hz tone."""
    width, height, frames, rate = 64, 48, 15, 22050
    count = rate // frames

    def chunk(kind, data):
        return kind + struct.pack("<I", len(data)) + data + bytes(len(data) & 1)

    def group(kind, data):
        return chunk(b"LIST", kind + data)

    def stream(kind, scale, rate_, length, size, sample):
        return chunk(b"strh", struct.pack("<4s4sIHHIIIIIIII4h", kind, bytes(4), 0, 0, 0, 0, scale, rate_, 0, length, size, 0,
                                          sample, 0, 0, width, height))

    size = width * height * 3
    video = stream(b"vids", 1, frames, frames, size, 0) + chunk(
        b"strf", struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0, size, 0, 0, 0, 0))
    audio = stream(b"auds", 2, 2 * rate, frames * count, 2 * count, 2) + chunk(
        b"strf", struct.pack("<HHIIHHH", 1, 1, rate, 2 * rate, 2, 16, 0))
    header = chunk(b"avih", struct.pack("<10I4I", 1000000 // frames, 0, 0, 0x10, frames, 0, 2, size, width, height, 0, 0, 0, 0))
    movie = index = b""
    for n in range(frames):
        picture = b"".join(bytes((x * 4 + n * 8 & 255, y * 5 & 255, 255 if (x + n) % 16 < 8 else 0))
                           for y in reversed(range(height)) for x in range(width))
        sound = struct.pack(f"<{count}h", *(int(8000 * math.sin(2 * math.pi * 441 * (n * count + i) / rate))
                                            for i in range(count)))
        for kind, data in ((b"00db", picture), (b"01wb", sound)):
            index += kind + struct.pack("<III", 0x10, 4 + len(movie), len(data))
            movie += chunk(kind, data)
    return chunk(b"RIFF", b"AVI " + group(b"hdrl", header + group(b"strl", video) + group(b"strl", audio)) +
                 group(b"movi", movie) + chunk(b"idx1", index))


VDSCRIPT = """VirtualDub.Open("C:\\\\Temp\\\\in.avi");
VirtualDub.audio.SetMode(1);
VirtualDub.audio.SetCompression(17,22050,1,4,11100,512,2,"+QM=");
VirtualDub.video.SetMode(3);
VirtualDub.video.SetCompression(0x6376736d,5,9000,0);
VirtualDub.SaveAVI("C:\\\\Temp\\\\small.avi");
VirtualDub.Open("C:\\\\Temp\\\\small.avi");
VirtualDub.video.SetCompression();
VirtualDub.audio.SetCompression();
VirtualDub.SaveWAV("C:\\\\Temp\\\\out.wav");
VirtualDub.SaveAVI("C:\\\\Temp\\\\out.avi");
VirtualDub.Close();
"""
def wave():
    """A second of two tones, as a WAV file."""
    n = 44100
    data = b"".join(struct.pack("<hh", int(9000 * math.sin(i * .06)), int(7000 * math.sin(i * .09))) for i in range(n))
    return b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 2, n, 4 * n, 4, 16) + \
        b"data" + struct.pack("<I", len(data)) + data


CODE = "// \u05e9\u05dc\u05d5\u05dd \u0645\u0631\u062d\u0628\u0627 \u4f60\u597d\n#include <cstdio>\nint main() { return std::puts(\"text\") < 0; }\n"
INPUTS = {
    **{name: {"Temp/in.avi": avi} for name in ("ffmpeg-encode", "ffmpeg-mf", "handbrake-encode", "ffplay", "mpv-play", "mpv-exclusive", "vlc-play")},
    "dosboxx": {"Temp/.keep": ""},
    # Without this the game asks whether to leave.
    "openttd": {"Apps/survey_ottd_openttd-16.0-windows-win64/openttd.cfg": "[gui]\nautosave_on_exit = true\n"},
    "out123-wave": {"Temp/in.wav": wave},
    "out123-wasapi": {"Temp/in.wav": wave},
    "virtualdub-job": {"Temp/in.avi": avi, "Temp/job.vdscript": VDSCRIPT},
    "mpchc-play": {"Temp/in.avi": avi},
    "scite": {"Temp/in.cpp": CODE},
    "scite-dwrite": {"Temp/in.cpp": CODE},
    "vlc-ddraw": {"Temp/bars.y4m": VIDEO},
    "pandoc-md": {"Temp/in.md": MARKDOWN},
    "cmake-e": {"Temp/in.md": MARKDOWN},
    "dot": {"Temp/g.dot": "digraph G { a -> b; b -> c; a -> c; }\n"},
    "ahk": {"Temp/hello.ahk": 'FileAppend "AutoHotkey " A_AhkVersion " says " (6*7) "`n", "*"\nExitApp 7\n'},
    # Portable KeePassXC keeps settings beside the executable. Reset them so
    # every run starts at the first-run "check for updates?" question.
    "keepassxc": {"Apps/census_keepassxc_KeePassXC-2.7.9-Win64/config/keepassxc.ini": "[General]\nConfigVersion=2\n"},
}

# Files a program should write. The report has their sizes.
OUTPUTS = {
    "virtualdub-job": ["Temp/small.avi", "Temp/out.wav", "Temp/out.avi"],
    "ffmpeg-encode": ["Temp/ffmpeg.mp4"],
    "ffmpeg-mf": ["Temp/mf.mp4"],
    "handbrake-encode": ["Temp/handbrake.mkv"],
    "dosboxx": ["Temp/dos.txt"],
}

# Scripted input per GUI case; each line is consumed in order (see
# --events). The default closes the main window.
EVENTS = {
    # The program's only window is a modal dialog.
    "jpegview": "class=#32770 close\n",
    # First-run question box, which a 500 ms timer opens over the main window.
    # Naming it keeps a fast start from closing the main window before it.
    "keepassxc": 'title="Check for updates on startup?" close\nmain close\n',
    # Tray programs: closing the window (Everything) leaves them running; the
    # user leaves through the icon's menu.
    "everything": "main close\ntray menu\nclass=#32768 command 40006\n",
    "ditto": "tray menu\nclass=#32768 command 32772\n",
    "mpchc-play": "", # it leaves by itself
    "openmpt-play": "main command 32776\n", # Player > Play; the limit ends the song
    # Each plays for a while before its window is closed.
    "scummvm-lure": "wait 20000\nmain close\n",
    # Close, confirm, and leave the text screen at the end.
    "chocolate-doom": "wait 15000\nmain close\nwait 1000\nmain close\nwait 4000\nmain close\n",
    "openttd": "wait 20000\nmain close\n",
}

# The first run of a program in a prefix may ask a question that later runs do
# not: the answer is saved. A marker beside the program records a clean exit.
FIRST_RUN_EVENTS = {
    # A progress dialog while it looks for plug-ins, then two welcome dialogs
    # over the main window.
    "audacity": 'title="App updates" close\ntitle="Welcome to Audacity!" close\ntitle="Audacity" close\n',
    # "Do you want to check periodically for MPC-HC updates?" has only Yes and
    # No buttons, so closing it does nothing (as on Windows). Answer No (7).
    "mpchc": "class=#32770 command 7\nmain close\n",
    "mpchc-play": "class=#32770 command 7\n",
    # The licence and the introduction, each in a dialog of its own, then the
    # main window.
    "virtualdub": "class=#32770 close\nclass=#32770 close\nmain close\n",
    # The Welcome window, then the main window.
    "qview": 'title="Welcome" close\ntitle="qView" close\n',
    # The first-start setup window, then the configuration window.
    "flameshot": "main close\nmain close\n",
}

# What a program keeps in the prefix. After a run that did not end cleanly it is
# removed, so the next run is a first run again: Audacity would otherwise offer
# to recover the project of the stopped run, a question no script answers.
STATE = {
    "audacity": ["Users/Transmute/AppData/Roaming/audacity", "Users/Transmute/AppData/Local/audacity"],
}

# Commands for a program that serves other instances of itself. The program is
# started first; each command is a second process in the same prefix. The last
# one asks the program to leave.
CLIENTS = {
    "copyq": [["add", "first", "second"], ["read", "0", "1"], ["count"], ["exit"]],
}


# Games never end by themselves. An instruction limit stops them with exit
# code 125 and still reports the statistics, unlike the time limit.
RUNNER_ARGS = {name: ["--limit", "9000000000"] for name in ("gzdoom-ddraw", "gzdoom-ddraw-full")}
RUNNER_ARGS["openmpt-play"] = ["--limit", "1200000000"]


def serve(server, client, commands, deadline):
    """Run SERVER and COMMANDS against it; report the server and the clients' output."""
    left = lambda: max(1, deadline - time.time())
    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        main = subprocess.Popen(server, stdin=subprocess.DEVNULL, stdout=out, stderr=err)
        said = b""
        try:
            for command in commands:
                # The first command may come before the server listens.
                while True:
                    proc = subprocess.run([*client, *command], stdin=subprocess.DEVNULL,
                                          capture_output=True, timeout=left())
                    if proc.returncode == 0 or command is not commands[0] or main.poll() is not None \
                            or time.time() > deadline:
                        break
                    time.sleep(1)
                said += proc.stdout + (b"" if proc.returncode == 0 else b"[%s: %d]" % (command[0].encode(), proc.returncode))
            code = main.wait(left())
        except subprocess.TimeoutExpired:
            main.kill()
            main.wait()
            code = "timeout"
        out.seek(0)
        err.seek(0)
        return code, out.read() + said, err.read()


def run(runner, prefix, name, trace):
    src, exe, args, limit, gui = CASES[name]
    dest = prepare(runner, prefix, name)
    if dest is None:
        return {"name": name, "code": "absent"}
    for path, text in INPUTS.get(name, {}).items():
        target = Path(prefix) / path
        target.parent.mkdir(parents=True, exist_ok=True)
        if callable(text):
            target.write_bytes(text())
        else:
            target.write_text(text)
    outputs = [Path(prefix) / path for path in OUTPUTS.get(name, ())]
    for path in outputs:
        path.unlink(missing_ok=True)
    guest_dir = "C:\\Apps\\" + dest.name
    with tempfile.TemporaryDirectory() as scratch:
        events = Path(scratch) / "events"
        settled = dest.with_name(f"{dest.name}.{name}.ran")
        script = EVENTS.get(name, "main close\n")
        if not settled.exists():
            script = FIRST_RUN_EVENTS.get(name, script)
            for path in STATE.get(name, []):
                shutil.rmtree(Path(prefix) / path, ignore_errors=True)
        events.write_text(script)
        cmd = [runner, "--engine", "jit", "--stats", "--prefix", prefix, "--cwd", guest_dir]
        if gui and script:
            cmd += ["--events", str(events)]
        if trace:
            cmd.append("--trace")
        cmd += RUNNER_ARGS.get(name, [])
        cmd += [str(dest / exe), *args]
        start = time.time()
        try:
            limit = int(os.environ.get("APPS_LIMIT", limit))
            if name in CLIENTS:
                code, out, err = serve(cmd, [runner, "--prefix", prefix, "--cwd", guest_dir, str(dest / exe)],
                                       CLIENTS[name], start + limit)
            else:
                proc = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, timeout=limit)
                code, out, err = proc.returncode, proc.stdout, proc.stderr
        except subprocess.TimeoutExpired as e:
            code, out, err = "timeout", e.stdout or b"", e.stderr or b""
        elapsed = time.time() - start
        if code == 0:
            settled.touch()
        else:
            settled.unlink(missing_ok=True)
    text = err.decode("utf-8", "replace")
    log = Path(prefix) / "logs"
    log.mkdir(exist_ok=True)
    (log / f"{name}.err").write_text(text)
    (log / f"{name}.out").write_bytes(out)
    lines = [l for l in text.splitlines() if l.strip() and not l.startswith('{"host"')]
    misses = [l.split("GetProcAddress miss ", 1)[1] for l in lines if "GetProcAddress miss" in l]
    # A script closes every dialog, so an error message is easy to miss.
    messages = [l.split("message box: ", 1)[1][:200] for l in lines if l.startswith("message box: ")]
    first = next((l for l in lines if "transmute-win64:" in l or "unsupported" in l.lower()), "")
    stats = {}
    for line in text.splitlines():
        if line.startswith('{"host"'):
            try:
                stats = json.loads(line)
            except ValueError:
                pass
    gui_stats = {k: stats.get(k) for k in ("windows", "paints", "presents", "audio_frames", "exit_code") if k in stats}
    return {"name": name, "code": code, "seconds": round(elapsed, 1), "first": first.strip()[:240],
            **gui_stats, **({"files": {p.name: p.stat().st_size if p.exists() else None for p in outputs}} if outputs else {}),
            "messages": messages[:6], "misses": misses[:8], "stdout": out.decode("utf-8", "replace")[-200:]}


def main():
    # A program that starts itself or takes memory without end must not fill the machine.
    os.environ.setdefault("TRANSMUTE_MAX_PROCESSES", "64")
    os.environ.setdefault("TRANSMUTE_COMMIT_LIMIT", "8192")
    runner, prefix = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    names = sys.argv[3:] or list(CASES)
    trace = os.environ.get("APPS_TRACE") == "1"
    os.environ["TRANSMUTE_LOG_DIALOGS"] = "1"
    for name in names:
        print(json.dumps(run(runner, prefix, name, trace)), flush=True)


if __name__ == "__main__":
    main()
