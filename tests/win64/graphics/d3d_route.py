"""`--d3d dxvk=DIR` replaces the built-in Direct3D modules with PE files from DIR, on both engines."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

runner, fixture, stand_in, scratch = map(Path, sys.argv[1:])
with tempfile.TemporaryDirectory(dir=scratch) as root:
    dlls = Path(root) / "dlls"
    dlls.mkdir()
    for name in ("d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"):
        shutil.copy(stand_in, dlls / name)
    for mode in ("interp", "jit"):
        for route, expected in ((["--d3d", "builtin"], b"built-in d3d11.dll\n"),
                                (["--d3d", f"dxvk={dlls}"], b"stand-in d3d11.dll\n"),
                                (["--d3d", f"dxvk={dlls}", "--d3d", "builtin"], b"built-in d3d11.dll\n")):
            run = subprocess.run([runner, "--engine", mode, "--prefix", str(Path(root) / "prefix"), *route, fixture],
                                 stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
            assert run.returncode == 0 and run.stdout == expected, (route, run)
    # A missing DLL names the fetch script instead of silently using the built-in module.
    (dlls / "dxgi.dll").unlink()
    run = subprocess.run([runner, "--d3d", f"dxvk={dlls}", fixture], capture_output=True, timeout=30)
    assert run.returncode and b"fetch-dxvk.sh" in run.stderr, run
print("d3d route: built-in default, DXVK directory override, missing DLL reported")
