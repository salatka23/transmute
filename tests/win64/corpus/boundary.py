"""Constrain application DLL lookup for both top-level and inherited x64 images."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile
import time

runner, fixtures, answer, scratch = map(Path, sys.argv[1:])
known = answer.read_bytes().replace(b"\r\n", b"\n")
started = time.perf_counter()
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        base = Path(root).absolute()
        prefix, app = base / "prefix", base / "prefix" / "kid"
        app.mkdir(parents=True)
        executable, dll = app / "Guest.exe", app / "FxCorpus_DlL.DLL"
        external = fixtures / "fxcorpus_dll.dll"
        launcher = fixtures / "fx_boundary.exe"
        shutil.copyfile(fixtures / "fx_dll_user.exe", executable)
        shutil.copyfile(external, dll)

        def run(image, success=False):
            result = subprocess.run([runner, "--engine", engine, "--prefix", prefix, image],
                                    capture_output=True, timeout=15)
            if success:
                assert result.returncode == 0 and result.stdout.replace(b"\r\n", b"\n") == known, result
            else:
                assert result.returncode != 0 and not result.stdout, result
                if image == launcher:
                    assert result.returncode == 37, result
            assert not (base / "escape").exists()

        run(executable, True)
        run(launcher, True)
        # Disallow both the symlink leaf and an executable parent reached
        # through a symlink. Neither link resolves inside any guest search.
        alias = base / "alias"
        alias.symlink_to(app, target_is_directory=True)
        run(alias / executable.name)
        dll.unlink()
        dll.symlink_to(external.absolute())
        run(executable)
        run(launcher)
        dll.unlink()
        shutil.copyfile(external, base / "external.dll")
        os.link(base / "external.dll", dll)
        run(executable)
        run(launcher)
print(f"case-folded DLL, direct + child link refusal, CRT edge cases {(time.perf_counter()-started)*1000:.2f} ms")
