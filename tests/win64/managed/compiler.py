"""Compile original C# on ARM64 and compare the unmodified PE with Mono and known answers."""

import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time


def check_executable(image):
    data = image.read_bytes()
    pe, = struct.unpack_from("<I", data, 0x3c)
    assert data[:2] == b"MZ" and data[pe:pe+4] == b"PE\0\0"
    assert struct.unpack_from("<H", data, pe+4)[0] == 0x8664
    opt = pe + 24
    assert struct.unpack_from("<H", data, opt)[0] == 0x20b
    stub, = struct.unpack_from("<I", data, opt+16)
    cli, size = struct.unpack_from("<II", data, opt+112+14*8)
    assert stub and cli and size >= 72
    return data


def reject_library(runner, exe, dll, alternate):
    # Deliberately broken copies stay in a private test directory. A missing
    # DLL, a matching filename with the wrong identity and non-IL code each
    # have a distinct diagnostic and must fail before any native initializer.
    original = dll.read_bytes()
    mixed = bytearray(original)
    pe, = struct.unpack_from("<I", mixed, 0x3c)
    cli, = struct.unpack_from("<I", mixed, pe+24+112+14*8)
    sections, = struct.unpack_from("<H", mixed, pe+6)
    optional, = struct.unpack_from("<H", mixed, pe+20)
    for i in range(sections):
        va, size, offset = struct.unpack_from("<III", mixed, pe+24+optional+40*i+12)
        if va <= cli and cli+72 <= va+size:
            struct.pack_into("<I", mixed, offset+cli-va+16, 0x10)
            break
    else:
        raise AssertionError("CLI header is not file-backed")
    try:
        for image, reason in ((None, b"missing managed assembly Library"),
                              (alternate, b"managed assembly identity mismatch"),
                              (mixed, b"expected pure IL library")):
            if image is None:
                dll.unlink()
            else:
                dll.write_bytes(image)
            for engine in ("jit", "interp"):
                p = subprocess.run([runner, "--engine", engine, "--prefix", exe.parent / engine,
                                    "--stats", exe, "1"], cwd=exe.parent, timeout=10,
                                   stdin=subprocess.DEVNULL, capture_output=True)
                assert p.returncode == 125 and not p.stdout and reason in p.stderr, (reason, p.stderr[-300:])
                stats = json.loads(p.stderr.splitlines()[0])
                assert stats["exit_code"] is None and not stats["dll_attaches"] and not stats["fallback"]
    finally:
        dll.write_bytes(original)


def run(runner, prefix, scratch, name):
    mono = prefix / "bin/mono-sgen"
    bcl = prefix / "lib/mono/4.5"
    mcs = bcl / "mcs.exe"
    if not mono.exists() and not mcs.exists():
        print("Optional compiler missing. Run scripts/win64/bootstrap-mcs.sh")
        return 77
    source = Path(__file__).resolve().with_name(name+".cs")
    cases = json.loads(source.with_suffix(".json").read_text(encoding="utf-8"))
    before = time.monotonic()
    executions = il = native = 0
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        work = Path(root)
        # Keep the optional oracle's settings away from both the runtime and
        # the user's home. Guest runs receive neither the CLI paths nor DLLs.
        env = dict(os.environ, HOME=root, CFFIXED_USER_HOME=root, TMPDIR=root, MONO_PATH=str(bcl),
                   MONO_CFG_DIR=str(prefix / "etc"), MONO_GAC_PREFIX=str(prefix))
        if name == "Interop":
            (work / "guest").mkdir()
            shutil.copyfile(scratch / "fixtures/interop.dll", work / "guest/interop.dll")
            shutil.copyfile(scratch / "fixtures/libinterop.dylib", work / "libinterop.dylib")
        for mode in ("+", "-"):
            exe = work / (name+mode+".exe")
            def compile_image(output, input_file, *flags):
                subprocess.run([mono, mcs, "-noconfig", "-nostdlib", "-r:"+str(bcl / "mscorlib.dll"),
                                "-optimize"+mode, "-platform:x64", *flags, "-out:"+str(output), input_file],
                               check=True, env=env, cwd=work, timeout=30)

            dll = None
            if name == "LibraryClient":
                dll = work / "Library.dll"
                compile_image(dll, source.with_name("Library.cs"), "-target:library")
                library = check_executable(dll)
                compile_image(exe, source, "-r:"+str(dll))
            elif name in ("Linq", "Ledger"):
                # Compile against the reference assembly only. The guest
                # receives no compiler framework libraries.
                compile_image(exe, source, "-r:"+str(bcl / "System.Core.dll"))
            else:
                compile_image(exe, source)
            original = check_executable(exe)
            guest_exe = exe
            if name == "Interop":
                guest_exe = work / "guest" / exe.name
                guest_exe.write_bytes(original)
            for index, case in enumerate(cases):
                args = case["args"] if isinstance(case, dict) else case
                expected_files = case.get("files",{}) if isinstance(case,dict) else {}
                for filename in expected_files:
                    assert filename and filename == Path(filename).name and filename not in (".",".."), filename
                    # A previous case cannot supply the bytes being checked.
                    for drive in (work,work/"jit",work/"interp"):
                        (drive/filename).unlink(missing_ok=True)
                def check_files(drive):
                    for filename, text in expected_files.items():
                        path = drive / filename
                        assert path.is_file() and not path.is_symlink(), path
                        assert path.read_bytes() == text.encode("utf-8"), (drive,filename,args)

                ref = subprocess.run([mono, exe, *args], env=env, cwd=work, timeout=10,
                                     stdin=subprocess.DEVNULL, capture_output=True)
                assert 0 <= ref.returncode < 125 and not ref.stderr, (args, ref)
                if isinstance(case, dict):
                    assert (ref.returncode, ref.stdout) == (case["exit"], case["stdout"].encode("utf-8")), (case, ref)
                check_files(work)
                expected = ref.stdout.replace(b"\n", b"\r\n")
                for engine in ("jit", "interp"):
                    p = subprocess.run([runner, "--engine", engine, "--prefix", work / engine,
                                        "--stats", guest_exe, *args], cwd=work, timeout=10,
                                       stdin=subprocess.DEVNULL, capture_output=True)
                    if p.returncode != ref.returncode or p.stdout != expected:
                        raise AssertionError((name, mode, engine, args, p.returncode, p.stdout, expected, p.stderr[-280:]))
                    stats = json.loads(p.stderr)
                    assert stats["exit_code"] == ref.returncode and stats["host"] == "arm64", stats
                    assert stats["managed_instructions"] and stats["managed_methods"], stats
                    assert not stats["exceptions"] and not stats["fallback"], stats
                    assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
                    assert bool(stats["interpreted"]) == (engine == "interp"), stats
                    check_files(work / engine)
                    if name == "Ledger":
                        assert stats["managed_native_calls"] == 1, stats
                        assert stats["managed_suspensions"] == stats["managed_resumptions"] == (5,7,6,4,0)[index], stats
                    if name == "Tasks":
                        assert stats["managed_suspensions"] == stats["managed_resumptions"] == 1, stats
                    if name == "Async":
                        assert stats["managed_suspensions"] == stats["managed_resumptions"] == 3, stats
                    if name == "Interop":
                        assert stats["managed_native_calls"] >= 8, stats
                        assert stats["jit_instructions"] + stats["interpreted"] > 100, stats
                    if name == "Packed":
                        assert 8_388_665 <= stats["managed_peak_bytes"] < 10_485_760, stats
                    if name == "Comparison":
                        assert stats["managed_native_calls"] >= 5, stats
                    if name == "Collection":
                        # Each hot iteration discards a large byte array.
                        # Live nested, interior and delegate roots must survive.
                        assert stats["managed_collections"] >= 10, stats
                        assert 4999 <= stats["managed_reclaimed"] < stats["managed_allocations"], stats
                        assert 0 < stats["managed_live_bytes"] < stats["managed_peak_bytes"] < 4 << 20, stats
                    if dll:
                        assert not stats["dll_attaches"] and not stats["tls_callbacks"], stats
                    executions += 1
                    il += stats["managed_instructions"]
                    native += stats["jit_instructions"] + stats["interpreted"]
            if dll:
                assert dll.read_bytes() == library, "guest changed the managed DLL"
                wrong = work / "Other.dll"
                compile_image(wrong, source.with_name("Library.cs"), "-target:library")
                reject_library(runner, exe, dll, check_executable(wrong))
            assert original == guest_exe.read_bytes() == exe.read_bytes(), "guest changed the compiler output"
    assert executions == len(cases)*4 > 0
    print(f"{name} compiler modes=2 guest runs={executions} IL={il} x64={native} "
          f"fallback=0 elapsed_ms={1000*(time.monotonic()-before):.2f}")
    return 0


if __name__ == "__main__":
    sys.exit(run(*(Path(p).resolve() for p in sys.argv[1:4]), sys.argv[4]))
