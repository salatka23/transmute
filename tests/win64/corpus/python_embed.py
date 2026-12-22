"""Run an owned AMD64 PE client of the open-source CPython DLL under both engines."""

from hashlib import sha256
import io
import json
from pathlib import Path, PurePosixPath
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time

runner, fixture, scratch, dll, source = map(Path, sys.argv[1:6])
mode = sys.argv[6]
if mode not in ("version", "embed"):
    raise SystemExit("unknown CPython workload")


def verified(path, size, digest):
    if not path.is_file():
        print(f"Missing optional {path.name}. Run scripts/win64/fetch-python353.sh.")
        raise SystemExit(77)
    if path.stat().st_size != size:
        raise SystemExit(f"Unexpected size of {path.name}")
    data = path.read_bytes()
    if sha256(data).hexdigest() != digest:
        raise SystemExit(f"Unexpected SHA-256 for {path.name}")
    return data


def prepare_stdlib(archive, drive):
    # No extractall. Only regular, pure Python modules under Lib are needed.
    omit = {"test", "tests", "idlelib", "tkinter", "turtledemo", "ensurepip", "site-packages"}
    manifest = []
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:xz") as tar:
        for member in tar:
            path = PurePosixPath(member.name)
            if (not member.isfile() or path.suffix != ".py" or path.parts[:2] != ("Python-3.5.3", "Lib")
                    or omit.intersection(path.parts[2:])):
                continue
            relative = Path(*path.parts[1:])
            if relative.is_absolute() or ".." in relative.parts:
                raise SystemExit("Invalid CPython member path")
            target = drive / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            data = tar.extractfile(member).read()
            with target.open("xb") as out:
                out.write(data)
            manifest.append(sha256(data).hexdigest() + "  " + relative.as_posix())
    digest = sha256("".join(row + "\n" for row in sorted(manifest)).encode()).hexdigest()
    if len(manifest) != 615 or digest != "7a0e6d06a669728638b948a525a724f02773d90781fc001028589050f13a47f8":
        raise SystemExit("Unexpected CPython pure-library file list or content")


library = verified(dll, 3930112, "002e2e1cdbaea3d0ad416bfa95fd70f3ea51597c1ac963fc2c82e0cf011a205e")
if mode == "embed":
    archive = verified(source, 15213396, "eefe2ad6575855423ab630f5b51a8ef6e5556f774584c06beab4926f930ddbb0")
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        work = Path(root).resolve()
        drive = work / "drive"
        temp = drive / "Temp"
        temp.mkdir(parents=True)
        for directory in ("home", "tmp"):
            (work / directory).mkdir()
        (drive / "python35.dll").write_bytes(library)
        shutil.copyfile(fixture, drive / "embed.exe")
        if mode == "embed":
            prepare_stdlib(archive, drive)
        environment = {"HOME": str(work / "home"), "CFFIXED_USER_HOME": str(work / "home"),
                       "TMPDIR": str(work / "tmp"), "LC_ALL": "C", "TRANSMUTE_TIME_ZONE": "UTC"}
        then = time.perf_counter()
        run = subprocess.run([runner.resolve(), "--engine", engine, "--prefix", drive, "--stats",
                              "--arg", str(int(mode == "embed")), "--limit", "500000000", drive / "embed.exe"],
                             env=environment, cwd=work, stdin=subprocess.DEVNULL, capture_output=True, timeout=100)
        elapsed = (time.perf_counter()-then)*1000
        if run.returncode:
            raise SystemExit(f"CPython {mode} {engine} exit={run.returncode} {run.stdout[:240]!r} "
                             f"{run.stderr[:300]!r} ... {run.stderr[-300:]!r}")
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and not stats["fallback"] and not stats["exceptions"], stats
        assert stats["dll_attaches"] and stats["dll_detaches"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        expected = b"CPython 3.5.3 win32\r\n"
        if mode == "embed":
            expected += b"embedded Python OK\r\n"
            assert (temp / "marshal-Δ.bin").read_bytes() == struct.pack("<I", 0x5132857f)
            assert (temp / "registry.bin").read_bytes() == "old-form-Ω".encode() + struct.pack("<I", 700700)
            assert (temp / "calendar.txt").read_bytes() == b"2000-02-29 Tuesday 12:34:56\r\n"
            total = 128*129*257//6
            assert (temp / "result-Ω.txt").read_bytes() == f"Python {total}\r\n".encode()
            assert not list(drive.rglob("*.pyc"))
        assert run.stdout == expected, run.stdout
        print(f"CPython {mode} {engine} {elapsed:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
