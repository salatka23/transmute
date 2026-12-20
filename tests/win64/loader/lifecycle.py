"""Prove DLL lifetime, rollback and TLS from independently linked AMD64 PEs."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, clang, linker, dlltool, scratch = (Path(arg).absolute() for arg in sys.argv[1:])
src = Path(__file__).resolve().parent
fixtures = src.parent / "fixtures"

with tempfile.TemporaryDirectory(dir=scratch, prefix="lifecycle-") as root:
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

    def module(name, defines, imports=(), extra=(), directory=app):
        obj = work / "module.obj"
        build(clang, "--target=x86_64-pc-windows-msvc", "-O2", "-ffreestanding", "-fno-builtin",
              "-fno-stack-protector", "-nostdinc", "-Wall", "-Werror", "-I", fixtures,
              *("-D"+d for d in defines.split()), "-c", src / "lifecycle.c", "-o", obj)
        if name == "driver":
            flags = ["/entry:entry", "/subsystem:console", f"/out:{directory / 'driver.exe'}"]
        else:
            flags = ["/dll", "/noentry" if name == "recorder" else "/entry:DllMain",
                     f"/out:{directory / (name+'.dll')}", f"/implib:{work / (name+'.lib')}"]
        build(linker, "/nologo", "/machine:x64", "/timestamp:0", "/nodefaultlib", *flags, *extra,
              obj, *(f"{dep}.lib" for dep in imports))

    library("kernel", (fixtures / "kernel32.def").read_text() + "\n GetModuleHandleExW\n")
    library("absent", "LIBRARY absent.dll\nEXPORTS\n value\n")
    library("wrong_target", "LIBRARY leaf.dll\nEXPORTS\n missing_symbol\n")
    library("unsupported", "LIBRARY kernel32.dll\nEXPORTS\n MissingLifecycleService\n")
    library("forward", "LIBRARY cycle_a.dll\nEXPORTS\n seed\n")
    module("recorder", "RECORDER", extra=("/base:0x190000000",))
    module("driver", "DRIVER", ["kernel", "recorder"])
    module("leaf", "LEAF=73 ATTACH=1 DETACH=2", ["recorder"])
    module("plugin", "ATTACH=3 DETACH=4", ["recorder", "leaf"])
    module("reject", "REJECT ATTACH=5 DETACH=6", ["recorder", "leaf"])
    module("other", "ATTACH=7 DETACH=8", ["recorder", "leaf"])
    module("missing", "ATTACH=15 DETACH=15", ["recorder", "absent"])
    module("wrong", "WRONG ATTACH=15 DETACH=15", ["recorder", "wrong_target"])
    module("trap", "TRAP", ["unsupported"])
    module("cycle_b", "CYCLE_B ATTACH=9 DETACH=14", ["recorder", "forward"])
    module("cycle_a", "CYCLE_A ATTACH=10 DETACH=11", ["recorder", "cycle_b"])
    module("cells", "CELLS", ["recorder"], extra=("/include:_tls_used",))
    module("leaf", "LEAF=42 ATTACH=1 DETACH=2", ["recorder"], directory=drive / "資料")
    (app / "bad.dll").write_bytes(b"MZ truncated")

    for mode in ("jit", "interp"):
        instructions = 0
        start = time.perf_counter()
        for case in range(1, 9):
            run = subprocess.run([runner, "--engine", mode, "--prefix", drive, "--stats",
                                  "--arg", str(case), app / "driver.exe"], env=env, cwd=work,
                                 stdin=subprocess.DEVNULL, capture_output=True, timeout=15)
            stats = json.loads(run.stderr.splitlines()[0])
            assert not stats["fallback"] and not stats["exceptions"] and not stats["windows"], stats
            assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
            assert bool(stats["interpreted"]) == (mode == "interp"), stats
            instructions += stats["jit_instructions"] + stats["interpreted"]
            if case == 7:
                assert run.returncode == 125 and not run.stdout, run
                assert b"kernel32.dll!MissingLifecycleService" in run.stderr, run
                assert b"at guest RIP" in run.stderr, run
                continue
            assert run.returncode == 0 and run.stdout == b"plugin lifecycle verified\n", (case, run)
            assert stats["dll_attaches"] == stats["dll_detaches"], (case, stats)
            if case == 6:
                assert stats["workers"] == 1 and stats["tls_callbacks"] == 1033, stats
        elapsed = (time.perf_counter()-start)*1000
        print(f"{mode} lifecycle cases=8 elapsed_ms={elapsed:.2f} instructions={instructions} fallback=0")
