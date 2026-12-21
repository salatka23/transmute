"""Verify the upstream SharpZipLib command-line client and managed x64 DLL.

The compiler and reference runner use an isolated ARM64 Mono installation.
The guest image directory contains only two locally built AMD64 images.
"""

import bz2
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

from compiler import check_executable


SOURCE_DIGEST = "f3e4eeec4ba32112db7aebea8dd9ea90f761a0c0a1f0544a7446e9cf934c823b"


def verify_inputs(source):
    digest = hashlib.sha256()
    files = sorted(source.rglob("*.cs")) + [source / "LICENSE.txt"]
    for path in sorted(files):
        if path.is_symlink() or not path.resolve().is_relative_to(source) or not path.is_file():
            raise ValueError("Invalid SharpZipLib source path")
        data = path.read_bytes()
        digest.update(path.relative_to(source).as_posix().encode() + b"\0")
        digest.update(struct.pack("<Q", len(data)) + data)
    if digest.hexdigest() != SOURCE_DIGEST:
        raise ValueError("SharpZipLib inputs differ from the approved v1.3.3 release")
    print(f"SharpZipLib C# source files={len(files)-1} digest={SOURCE_DIGEST}", flush=True)
    return sorted((source / "src").rglob("*.cs")), sorted((source / "samples").rglob("*.cs"))


def compile_images(prefix, source, work):
    library, sample = verify_inputs(source)
    bcl = prefix / "lib/mono/4.5"
    mono = prefix / "bin/mono-sgen"
    home = work / "private"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), TMPDIR=str(home),
               MONO_PATH=str(bcl), MONO_CFG_DIR=str(prefix / "etc"), MONO_GAC_PREFIX=str(prefix))
    images = work / "images"
    images.mkdir()
    dll = images / "ICSharpCode.SharpZipLib.dll"
    exe = images / "minibzip2.exe"
    refs = ["-r:" + str(bcl / name) for name in ("mscorlib.dll", "System.dll", "System.Core.dll")]

    def compile_to(target, files, *flags):
        subprocess.run([mono, bcl / "mcs.exe", "-noconfig", "-nostdlib", *refs,
                        "-optimize+", "-platform:x64", "-langversion:latest", *flags,
                        "-out:" + str(target), *files], cwd=images, env=env, stdin=subprocess.DEVNULL,
                       check=True, timeout=60)
        return check_executable(target)

    library_image = compile_to(dll, library, "-target:library")
    application = compile_to(exe, sample, "-r:" + str(dll))
    return mono, env, exe, dll, application, library_image


def payload():
    # Include byte extremes, long runs, overlapping strings and a UTF-8 suffix.
    return bytes(range(256)) * 3 + b"B" * 511 + b"abcabcab" * 13 + "Ω 🐟\n".encode()


def run_guest(runner, exe, engine, drive, args):
    start = time.monotonic()
    result = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats",
                             "--limit", "50000000", exe, *args], cwd=drive, stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=90)
    if result.returncode == 125:
        raise AssertionError((engine, args, result.stdout[-240:], result.stderr[-380:]))
    stats = json.loads(result.stderr)
    assert stats["host"] == "arm64", stats
    assert stats["managed_instructions"] and stats["managed_methods"], stats
    assert not stats["dll_attaches"] and not stats["tls_callbacks"], stats
    assert not stats["fallback"] and not stats["exceptions"], stats
    assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
    assert bool(stats["interpreted"]) == (engine == "interp"), stats
    print(f"SharpZipLib {engine} args={args} exit={result.returncode} "
          f"IL={stats['managed_instructions']} x64={stats['jit_instructions'] + stats['interpreted']} "
          f"managed_peak_bytes={stats['managed_peak_bytes']} fallback=0 "
          f"elapsed_ms={1000*(time.monotonic()-start):.2f}", flush=True)
    return result


def compare_cli(runner, mono, env, exe, work):
    original = payload()
    packed = bz2.compress(original, compresslevel=1)
    for mode, args, data, destination in (
            ("decode", ["-d", "source.bin.bz2"], packed, "source.bin"),
            ("encode", ["owned.bin"], original, "owned.bin.bz2")):
        reference = work / (mode + "-reference")
        reference.mkdir()
        (reference / args[-1]).write_bytes(data)
        expected = subprocess.run([mono, exe, *args], cwd=reference, env=env, stdin=subprocess.DEVNULL,
                                  capture_output=True, timeout=60)
        assert expected.returncode == 0 and not expected.stderr, (args, expected)
        output = (reference / destination).read_bytes()
        assert (bz2.decompress(output) if mode == "encode" else output) == original
        print(f"SharpZipLib {mode} bytes={len(output)} sha256={hashlib.sha256(output).hexdigest()}", flush=True)
        for engine in ("jit", "interp"):
            drive = work / (mode + "-" + engine)
            drive.mkdir()
            (drive / args[-1]).write_bytes(data)
            guest = run_guest(runner, exe, engine, drive, args)
            assert guest.returncode == expected.returncode, (engine, args, guest.returncode)
            assert guest.stdout.replace(b"\r\n", b"\n") == expected.stdout.replace(b"\r\n", b"\n")
            assert (drive / destination).read_bytes() == output
            assert (drive / args[-1]).exists() == (reference / args[-1]).exists()
            if (drive / args[-1]).exists():
                assert (drive / args[-1]).read_bytes() == data


def run(runner, prefix, scratch, sources=None):
    if sources is None:
        sources = Path(__file__).resolve().parents[3] / "artifacts/win64/sharpzip-cs"
    if not (prefix / "bin/mono-sgen").exists() or not sources.exists():
        print("Optional Mono compiler or SharpZipLib C# source package missing")
        return 77
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        work = Path(root)
        mono, env, exe, dll, application, library = compile_images(prefix, sources, work)
        compare_cli(runner, mono, env, exe, work)
        assert exe.read_bytes() == application and dll.read_bytes() == library, "compiler output changed"
    return 0


if __name__ == "__main__":
    sys.exit(run(*(Path(s).resolve() for s in sys.argv[1:])))
