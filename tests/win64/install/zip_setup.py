"""Install the official AMD64 package, use its CLI + DLL, then uninstall in a fresh prefix."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import zipfile


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("registration", type=Path)
parser.add_argument("installer", type=Path)
parser.add_argument("--engine", choices=("jit", "interp"), default="jit")
args = parser.parse_args()
runner = args.runner.resolve(strict=True)
if not args.installer.is_file():
    print("Optional x64 setup missing. Run scripts/win64/fetch-7zip-setup.sh before testing.")
    raise SystemExit(77)
digest = "9b697f65ecc2d9b0152f5ee96d72dde522a7827690349d9307935dacf40f42ec"
if hashlib.sha256(args.installer.read_bytes()).hexdigest() != digest:
    raise SystemExit("Unexpected 7-Zip setup digest")


def manifest(folder):
    return {f.relative_to(folder).as_posix(): hashlib.sha256(f.read_bytes()).hexdigest()
            for f in folder.rglob("*") if f.is_file()}


with tempfile.TemporaryDirectory(prefix="7zip-setup-", dir=runner.parent) as temp:
    root = Path(temp)
    prefix = root / "drive"
    app = prefix / "Apps/7-Zip"
    home = root / "home"
    for folder in (prefix / "Apps", prefix / "Windows", prefix / "Users/Transmute", prefix / "Temp", home):
        folder.mkdir(parents=True)
    env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), TMPDIR=str(home))
    setup = prefix / "setup64.exe"
    shutil.copyfile(args.installer, setup)
    owned = b"Hello! " * 2600
    with zipfile.ZipFile(prefix / "owned.zip", "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("folder/Ω.txt", owned)
    original_archive = (prefix / "owned.zip").read_bytes()

    def run(label, program, *arguments, entry=0, children=0):
        start = time.perf_counter()
        result = subprocess.run([runner, "--engine", args.engine, "--limit", "1200000000", "--stats",
                                 "--wait-children", "--prefix", prefix, "--arg", str(entry),
                                 program, *arguments], capture_output=True, timeout=165, env=env,
                                stdin=subprocess.DEVNULL)
        duration = time.perf_counter() - start
        if result.returncode:
            raise SystemExit(f"{label} exited {result.returncode} {result.stdout[-300:]!r} {result.stderr[-500:]!r}")
        stats = json.loads(result.stderr)
        assert stats["host"] == "arm64" and stats["exit_code"] == stats["exceptions"] == 0, stats
        assert stats["windows"] == 0, stats
        tree = stats["children"]
        assert tree["count"] == children and not tree["nonzero"] and not tree["missing"], tree
        for counts in [stats, tree] if children else [stats]:
            assert counts["fallback"] == 0, counts
            assert bool(counts["jit_instructions"]) == (args.engine == "jit"), counts
            assert bool(counts["interpreted"]) == (args.engine == "interp"), counts
        print(f"{label} {args.engine} {duration*1000:.2f} ms",
              {k: stats[k] for k in ("jit_instructions", "interpreted", "fallback", "services",
                                      "dll_attaches", "dll_detaches", "children")}, flush=True)
        return result.stdout.replace(b"\r\n", b"\n"), stats

    assert run("clean", args.registration)[0] == b"absent\n"
    run("install", setup, "/S", r"/D=C:\Apps\7-Zip")
    actual = manifest(app)
    # Independent reference from the verified SFX's 7z payload extracted by
    # Darwin bsdtar. Compare every path and file digest, including translations.
    archive = root / "payload.7z"
    reference = root / "reference"
    reference.mkdir()
    with setup.open("rb") as f:
        f.seek(45568)
        archive.write_bytes(f.read())
    subprocess.run(["/usr/bin/tar", "-xf", archive, "-C", reference], check=True, timeout=20)
    expected = manifest(reference)
    assert len(expected) == 107 and actual == expected, (actual.keys() ^ expected.keys())
    table = "".join(f"{actual[k]}  {k}\n" for k in sorted(actual)).encode()
    assert hashlib.sha256(table).hexdigest() == "cba6ad6f2ac9b9996fe7ef0fce696eaa46747fb2b08804ce6af641a41e875dc2"
    assert run("registered", args.registration, entry=1)[0] == b"registered\n"
    for command in [("t", "owned.zip"), ("x", "-y", "-oextracted", "owned.zip")]:
        out, stats = run(command[0], app / "7z.exe", *command)
        assert b"Everything is Ok" in out and b"7-Zip 26.06 (x64)" in out, out
        assert stats["dll_attaches"] == stats["dll_detaches"] == 1, stats
    extracted = prefix / "extracted/folder/Ω.txt"
    assert extracted.read_bytes() == owned
    saved = hashlib.sha256(owned).hexdigest()
    run("uninstall", app / "Uninstall.exe", "/S", children=1)
    assert not app.exists()
    assert run("removed", args.registration)[0] == b"absent\n"
    assert (prefix / "owned.zip").read_bytes() == original_archive
    assert hashlib.sha256(extracted.read_bytes()).hexdigest() == saved
    # Windows queues removal of this copy of the running helper at reboot.
    helpers = list((prefix / "Temp").glob("*/Uninst.exe"))
    assert len(helpers) == 1 and hashlib.sha256(helpers[0].read_bytes()).hexdigest() == expected["Uninstall.exe"]
    # Replay only the saved guest queue. Repeating it must have no effect.
    for applied in (2, 0):
        result = subprocess.run([runner, "--prefix", prefix, "--prefix-reboot"], capture_output=True,
                                env=env, stdin=subprocess.DEVNULL, check=True, timeout=10)
        assert json.loads(result.stdout) == dict(applied=applied, missing=0, failed=0, first_error=0)
        assert not any((prefix / "Temp").iterdir())
        assert (prefix / "owned.zip").read_bytes() == original_archive
        assert hashlib.sha256(extracted.read_bytes()).hexdigest() == saved
    print(f"verified {len(actual)} files, extracted SHA-256 {saved}, removed program, registration and helper")
