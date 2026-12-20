"""Private Win64 assembly lookup from a real linker's embedded resource."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

runner, clang, linker, dlltool, scratch = (Path(arg).absolute() for arg in sys.argv[1:])
src = Path(__file__).resolve().parent
fixtures = src.parent / "fixtures"
namespace = 'urn:schemas-microsoft-com:asm.v1'
identity = 'type="win32" name="MIX.Art" version="2.3.4.5" processorArchitecture="AMD64"'
document = (f'<assembly xmlns="{namespace}" manifestVersion="1.0">'
            f'<assemblyIdentity {identity}/><file name="ORBIT.dll"/>'
            '<file name="second.DLL"/></assembly>')

with tempfile.TemporaryDirectory(dir=scratch, prefix="assembly-") as root:
    work = Path(root)
    app = work / "app"
    assembly = app / "mIx.aRt"
    assembly.mkdir(parents=True)
    env = dict(os.environ, HOME=root, CFFIXED_USER_HOME=root, TMPDIR=root)

    def build(*command):
        subprocess.run(command, cwd=work, env=env, check=True, timeout=15)

    for name in ("app", "dll"):
        extra = ["-DPRIVATE_EXPORTS"] if name == "dll" else []
        build(clang, "--target=x86_64-pc-windows-msvc", "-O2", "-ffreestanding", "-fno-builtin",
              "-fno-stack-protector", "-nostdinc", "-I", fixtures, *extra, "-c", src / "assembly.c",
              "-o", f"{name}.obj")
    build(dlltool, "-m", "i386:x86-64", "-d", fixtures / "kernel32.def", "-l", "kernel32.lib")
    flags = ["/machine:x64", "/timestamp:0", "/nodefaultlib"]
    build(linker, *flags, "/dll", "/noentry", "/out:orbit.dll", "dll.obj")
    dependency = "type='win32' name='MiX.Art' version='2.3.4.5' processorArchitecture='amd64'"
    neutral = "type='win32' name='MiX.Art' version='2.3.4.5'"
    wrong_cpu = neutral + " processorArchitecture='x86'"
    embedded = f"/manifestdependency:{dependency}"
    cases = {
        "app": ["/manifest:embed", embedded],
        "neutral": ["/manifest:embed", f"/manifestdependency:{neutral}"],
        "wrong_cpu": ["/manifest:embed", f"/manifestdependency:{wrong_cpu}"],
        "secondary": ["/manifest:embed,id=2", embedded],
        "absent": ["/manifest:no"],
    }
    for stem, options in cases.items():
        build(linker, *flags, "/entry:entry", "/subsystem:console", f"/out:app/{stem}.exe", *options,
              "app.obj", "orbit.lib", "kernel32.lib")
    for name in ("Orbit.DLL", "second.dll", "spare.dll"):
        shutil.copyfile(work / "orbit.dll", assembly / name)
    manifest = assembly / "MiX.aRT.Manifest"

    def run(engine, label, expected=False, stem="app"):
        start = time.perf_counter()
        result = subprocess.run([runner, "--engine", engine, "--prefix", work / "prefix", "--stats",
                                 app / f"{stem}.exe"], cwd=work, env=env,
                                stdin=subprocess.DEVNULL, capture_output=True, timeout=5)
        elapsed = (time.perf_counter()-start)*1000
        stats = json.loads(result.stderr.splitlines()[0])
        assert not stats["fallback"] and not stats["windows"], (label, stats)
        if expected:
            assert result.returncode == 0 and result.stdout == b"private assembly imports verified\n", (label, result)
            assert (stats["jit_instructions"] > 0) == (engine == "jit"), stats
            assert (stats["interpreted"] > 0) == (engine == "interp"), stats
            assert stats["relocations"] and not stats["exceptions"], stats
            print(f"{engine} {label} elapsed_ms={elapsed:.2f} jit={stats['jit_instructions']} "
                  f"interp={stats['interpreted']} fallback=0", flush=True)
        else:
            assert result.returncode == 125 and not result.stdout, (label, result)
            assert b"unresolved import orbit.dll!private_value" in result.stderr, (label, result)
            assert not stats["jit_instructions"] and not stats["interpreted"], stats

    for mode in ("jit", "interp"):
        manifest.write_text(document, encoding="utf-8")
        run(mode, "valid", True)
        run(mode, "missing embedded dependency", stem="absent")
        run(mode, "wrong resource id", stem="secondary")
        run(mode, "wrong dependency CPU", stem="wrong_cpu")
        manifest.write_text(document.replace(' processorArchitecture="AMD64"', ''), encoding="utf-8")
        run(mode, "neutral identity", True, "neutral")
        manifest.write_text(document.replace("AMD64", "*"), encoding="utf-8-sig")
        run(mode, "wildcard identity", True)
        manifest.write_text(document, encoding="utf-16")
        run(mode, "UTF-16", True)
        negatives = {
            "missing file entry": document.replace("ORBIT.dll", "anything.dll"),
            "wrong type": document.replace("win32", "managed"),
            "wrong name": document.replace("MIX.Art", "Mix.Other"),
            "wrong version": document.replace("2.3.4.5", "2.3.4.6"),
            "invalid version": document.replace("2.3.4.5", "2.3.4.65536"),
            "wrong architecture": document.replace("AMD64", "x86"),
            "wrong namespace": document.replace(namespace, "urn:test"),
            "nonlocal path": document.replace("ORBIT.dll", "../mIx.aRt/Orbit.DLL"),
            "parent escape": document.replace("ORBIT.dll", "../../orbit.dll"),
            "ambiguous identity": document.replace("<file ", f"<assemblyIdentity {identity}/><file ", 1),
            "mismatched token": document.replace('AMD64"', 'AMD64" publicKeyToken="0123456789abcdef"'),
            "mismatched language": document.replace('AMD64"', 'AMD64" language="de-DE"'),
            "wrong manifest version": document.replace('manifestVersion="1.0"', 'manifestVersion="2.0"'),
            "wrong namespace file": document.replace("<file ", '<file xmlns="urn:other" ', 1),
            "absolute path": document.replace("ORBIT.dll", r"C:\Orbit.DLL"),
            "element outside assembly": "<outer>" + document + "</outer>",
            "malformed XML": document[:-1],
            "oversized XML": document.replace("</assembly>", " " * 1048576 + "</assembly>"),
            "external XML": f'<!DOCTYPE assembly SYSTEM "{(work / "must-not-open").as_uri()}">' + document,
            "internal entity": '<!DOCTYPE assembly [<!ENTITY alias "ORBIT.dll">]>' +
                               document.replace("ORBIT.dll", "&alias;"),
        }
        for label, xml in negatives.items():
            manifest.write_text(xml, encoding="utf-8")
            run(mode, label)
        manifest.unlink()
        run(mode, "missing private manifest")
        outside = work / "outside.manifest"
        outside.write_text(document, encoding="utf-8")
        manifest.symlink_to(outside)
        run(mode, "linked private manifest")
        manifest.unlink()
        manifest.write_text(document, encoding="utf-8")
        dll = assembly / "Orbit.DLL"
        dll.unlink()
        dll.symlink_to(work / "orbit.dll")
        run(mode, "linked private DLL")
        dll.unlink()
        shutil.copyfile(work / "orbit.dll", dll)
        moved = work / "moved"
        assembly.rename(moved)
        assembly.symlink_to(moved, target_is_directory=True)
        run(mode, "linked assembly directory")
        assembly.unlink()
        moved.rename(assembly)
