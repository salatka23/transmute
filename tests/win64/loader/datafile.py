"""Load independently linked PE data files into an isolated guest drive."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

runner, clang, linker, dlltool, scratch = (Path(arg).absolute() for arg in sys.argv[1:])
src = Path(__file__).resolve().parent
fixtures = src.parent / "fixtures"
sys.path.insert(0, str(src.parent / "runtime"))
from resources import record, strings


def resource(marker):
    return (record(0, 0, 0, b"") + record(10, 42, 0x409, struct.pack("<I", marker)) +
            record(6, 3, 0x409, strings({1: "S+Ω"})))


with tempfile.TemporaryDirectory(dir=scratch, prefix="datafile-") as root:
    work = Path(root)
    drive = work / "drive"
    app = drive / "app"
    app.mkdir(parents=True)
    (drive / "資料").mkdir()
    env = dict(os.environ, HOME=root, CFFIXED_USER_HOME=root, TMPDIR=root)

    def build(*command):
        subprocess.run(command, cwd=work, env=env, check=True, timeout=15)

    def library(name, definition):
        path = work / f"{name}.def"
        path.write_text(definition)
        build(dlltool, "-m", "i386:x86-64", "-d", path, "-l", f"{name}.lib")

    library("kernel", (fixtures / "kernel32.def").read_text() +
            "\n LoadLibraryExA\n LoadLibraryExW\n VirtualQuery\n FindResourceW\n"
            " LoadResource\n LockResource\n SizeofResource\n")
    library("user", "LIBRARY user32.dll\nEXPORTS\n LoadStringW\n")
    library("missing", "LIBRARY absent.dll\nEXPORTS\n never_import\n")
    for variant in ("app", "poison", "ordinary"):
        build(clang, "--target=x86_64-pc-windows-msvc", "-O2", "-ffreestanding", "-fno-builtin",
              "-fno-stack-protector", "-nostdinc", "-Wall", "-Werror", "-I", fixtures,
              "-D" + variant.upper(), "-c", src / "datafile.c", "-o", f"{variant}.obj")
    (work / "words.res").write_bytes(resource(0x76543210))
    (work / "other.res").write_bytes(resource(0x2468ace0))
    flags = ["/nologo", "/timestamp:0", "/nodefaultlib"]
    build(linker, *flags, "/machine:x64", "/dll", "/entry:DllMain", "/include:_tls_used",
          "/out:drive/app/Words.dll", "poison.obj", "kernel.lib", "missing.lib", "words.res")
    build(linker, *flags, "/machine:x64", "/dll", "/entry:DllMain", "/out:drive/app/plain.dll",
          "ordinary.obj", "words.res")
    build(linker, *flags, "/machine:x86", "/dll", "/noentry", "/out:drive/app/legacy.dll", "words.res")
    build(linker, *flags, "/machine:x64", "/dll", "/noentry", "/out:drive/資料/plain.dll", "other.res")
    build(linker, *flags, "/machine:x64", "/entry:entry", "/subsystem:console", "/out:drive/app/program.exe",
          "app.obj", "kernel.lib", "user.lib")
    build(linker, *flags, "/machine:x64", "/entry:DllMain", "/subsystem:console", "/out:drive/app/other.exe",
          "poison.obj", "kernel.lib", "missing.lib", "words.res")

    raw = (app / "Words.dll").read_bytes()
    nt = struct.unpack_from("<I", raw, 60)[0]
    table = nt + 24 + struct.unpack_from("<H", raw, nt+20)[0]
    (app / "short.dll").write_bytes(raw[:80])
    (app / "linked.dll").symlink_to(drive / "資料/plain.dll")
    for name, pos, value in (("overlap", table+40+12, struct.unpack_from("<I", raw, table+12)[0]),
                             ("outside", table+20, 0xfffffe00),
                             ("extent", nt+24+112+2*8+4, 0xffffffff)):
        copy = bytearray(raw)
        struct.pack_into("<I", copy, pos, value)
        (app / f"{name}.dll").write_bytes(copy)

    for mode in ("jit", "interp"):
        start = time.perf_counter()
        run = subprocess.run([runner, "--engine", mode, "--prefix", drive, "--stats", app / "program.exe"],
                             env=env, cwd=work, stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
        elapsed = (time.perf_counter()-start)*1000
        assert run.returncode == 0 and run.stdout == b"isolated data and image resources verified\n", run
        stats = json.loads(run.stderr)
        assert not stats["fallback"] and not stats["exceptions"] and not stats["windows"], stats
        assert stats["dll_attaches"] == stats["dll_detaches"] == 1 and not stats["tls_callbacks"], stats
        assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
        assert bool(stats["interpreted"]) == (mode == "interp"), stats
        print(f"{mode} datafiles elapsed_ms={elapsed:.2f} instructions="
              f"{stats['jit_instructions'] + stats['interpreted']} services={stats['services']} "
              "fallback=0 dll_attaches=1 tls_callbacks=0")
