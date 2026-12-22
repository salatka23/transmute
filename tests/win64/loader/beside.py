"""Find the libraries that a plug-in imports beside the plug-in."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

runner, clang, linker, dlltool, scratch = (Path(arg).absolute() for arg in sys.argv[1:])
src = Path(__file__).resolve().parent
fixtures = src.parent / "fixtures"

with tempfile.TemporaryDirectory(dir=scratch, prefix="beside-") as root:
    work = Path(root)
    drive = work / "drive"
    plug = drive / "app/plug"
    plug.mkdir(parents=True)
    env = dict(os.environ, HOME=root, CFFIXED_USER_HOME=root, TMPDIR=root)

    def build(*command):
        subprocess.run(command, cwd=work, env=env, check=True, timeout=15)

    def library(name, definition):
        path = work / f"{name}.def"
        path.write_text(definition)
        build(dlltool, "-m", "i386:x86-64", "-d", path, "-l", f"{name}.lib")

    def compiled(name, *defines):
        build(clang, "--target=x86_64-pc-windows-msvc", "-O2", "-ffreestanding", "-fno-builtin",
              "-fno-stack-protector", "-fshort-wchar", "-nostdinc", "-Wall", "-Werror", "-I", fixtures,
              *defines, "-c", src / "beside.c", "-o", f"{name}.obj")

    def dll(out, *inputs):
        build(linker, "/nologo", "/timestamp:0", "/nodefaultlib", "/machine:x64", "/dll", "/entry:DllMain",
              f"/out:drive/app/{out}", *inputs)

    library("kernel", (fixtures / "kernel32.def").read_text() + "\n LoadLibraryExW\n")
    for name in ("helper", "near", "far"):
        library(name, f"LIBRARY {name}.dll\nEXPORTS\n where\n")
    compiled("app")
    compiled("program", "-DHELPER=1")
    compiled("beside", "-DHELPER=2")
    compiled("plugin", "-DPLUGIN")
    dll("helper.dll", "program.obj")
    dll("far.dll", "program.obj")
    dll("plug/helper.dll", "beside.obj")
    dll("plug/near.dll", "beside.obj")
    dll("plug/plugin.dll", "plugin.obj", "helper.lib")
    dll("plug/outer.dll", "plugin.obj", "far.lib")
    # deep -> middle -> near
    dll("plug/middle.dll", "plugin.obj", "near.lib", "/export:where=found")
    library("middle", "LIBRARY middle.dll\nEXPORTS\n where\n")
    dll("plug/deep.dll", "plugin.obj", "middle.lib")
    build(linker, "/nologo", "/timestamp:0", "/nodefaultlib", "/machine:x64", "/entry:entry",
          "/subsystem:console", "/out:drive/app/program.exe", "app.obj", "kernel.lib")

    for mode in ("jit", "interp"):
        run = subprocess.run([runner, "--engine", mode, "--prefix", drive, "--stats", drive / "app/program.exe"],
                             env=env, cwd=work, stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        assert run.returncode == 0, (run.returncode, run.stderr[-2000:])
        stats = json.loads(run.stderr.splitlines()[-1])
        # Four times the plug-in and its helper, the chain of three, and the
        # last one with the program's library.
        assert stats["dll_attaches"] == stats["dll_detaches"] == 4 * 2 + 3 + 2, stats
        print(f"{mode}: libraries beside plug-ins found")
