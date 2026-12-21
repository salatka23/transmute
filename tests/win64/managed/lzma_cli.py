"""Run an untouched publisher C# CLI through ARM64 Mono and both x64 backends.

All source, compiler inputs, compiled PEs and payloads stay in disposable
directories. The guest sees only its executable, inputs and working drive.
"""

import hashlib
import lzma
import json
import os
import re
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

from compiler import check_executable


def compile_cli(prefix, sources, work):
    bcl = prefix / "lib/mono/4.5"
    mono = prefix / "bin/mono-sgen"
    private = work / "home"
    private.mkdir()
    env = dict(os.environ, HOME=str(private), CFFIXED_USER_HOME=str(private), TMPDIR=str(private),
               MONO_PATH=str(bcl), MONO_CFG_DIR=str(prefix / "etc"), MONO_GAC_PREFIX=str(prefix))
    inputs = sorted(sources.rglob("*.cs"))
    if not inputs or any(p.is_symlink() or not p.resolve().is_relative_to(sources) for p in inputs):
        raise ValueError("Invalid LZMA C# source tree")
    identity = hashlib.sha256()
    for path in inputs:
        data = path.read_bytes()
        identity.update(path.relative_to(sources).as_posix().encode("utf-8") + b"\0")
        identity.update(struct.pack("<Q", len(data)))
        identity.update(data)
    source_sha = identity.hexdigest()
    if source_sha != "a38b1890de5551b2d19f1862bee63b3856b361f0a58abd206cde8835339ba38b":
        raise ValueError("LZMA C# inputs differ from the approved 26.06 release")
    print(f"LZMA C# source files={len(inputs)} digest={source_sha}", flush=True)
    exe = work / "LzmaAlone.exe"
    refs = ["-r:" + str(bcl / name) for name in ("mscorlib.dll", "System.dll", "System.Configuration.dll")]
    subprocess.run([mono, bcl / "mcs.exe", "-noconfig", "-nostdlib", *refs,
                    "-optimize+", "-platform:x64", "-out:" + str(exe), *inputs],
                   cwd=work, env=env, stdin=subprocess.DEVNULL, check=True, timeout=60)
    return mono, env, exe, check_executable(exe)


def fixture():
    # The first block includes all byte values, match copies at several
    # distances and a UTF-8 suffix. Keep the dictionary small enough to run
    # the complete encoder under the managed heap budget.
    block = bytes(range(256)) + b"Transmute ARM64 " * 11
    payload = block * 3 + bytes(reversed(range(256))) + "Ω 🐟\n".encode()
    packed = lzma.compress(payload, format=lzma.FORMAT_ALONE,
                           filters=[{"id": lzma.FILTER_LZMA1, "dict_size": 65536}])
    assert packed[5:13] == b"\xff" * 8
    return payload, packed


def compare(runner, mono, env, exe, work, mode, original, source, args, destination):
    before = time.monotonic()
    stdin = subprocess.DEVNULL
    reference = work / ("mono-" + mode)
    reference.mkdir()
    if destination:
        (reference / args[-2]).write_bytes(source)
    result = subprocess.run([mono, exe, *args], cwd=reference, env=env, stdin=stdin,
                            capture_output=True, timeout=120)
    assert result.returncode == 0 and not result.stderr, (args, result)
    output = (reference / destination).read_bytes() if destination else b""
    if not destination:
        assert b"Usage:" in result.stdout
    elif args[0] == "d":
        assert output == original
    else:
        assert lzma.decompress(output, format=lzma.FORMAT_ALONE, memlimit=64 << 20) == original
        assert int.from_bytes(output[5:13], "little") == len(original)
    print(f"reference {mode} stdout_bytes={len(result.stdout)} output_bytes={len(output)}", flush=True)
    totals = [0, 0]
    peak = 0
    guest_ms = []
    for engine in ("jit", "interp"):
        drive = work / (engine + "-" + mode)
        drive.mkdir()
        if destination:
            (drive / args[-2]).write_bytes(source)
        start = time.monotonic()
        guest = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats",
                                "--limit", "50000000", exe, *args], cwd=drive, stdin=stdin,
                               capture_output=True, timeout=120)
        guest_ms.append(round(1000 * (time.monotonic() - start), 2))
        if guest.returncode != result.returncode:
            raise AssertionError((engine, args, guest.returncode, guest.stdout, guest.stderr[-380:]))
        stats = json.loads(guest.stderr)
        assert guest.stdout.replace(b"\r\n", b"\n") == result.stdout.replace(b"\r\n", b"\n"), (guest.stdout, result.stdout)
        assert stats["exit_code"] == 0 and stats["host"] == "arm64", stats
        assert stats["managed_instructions"] and stats["managed_methods"], stats
        peak = max(peak, stats["managed_peak_bytes"])
        if mode == "decode-8m":
            assert 8 << 20 <= stats["managed_peak_bytes"] < 16 << 20, stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        assert not stats["fallback"] and not stats["exceptions"], stats
        if destination:
            assert (drive / args[-2]).read_bytes() == source, "input changed"
            actual = (drive / destination).read_bytes()
            assert actual == output, (mode, engine, len(output), len(actual))
        totals[0] += stats["managed_instructions"]
        totals[1] += stats["jit_instructions"] + stats["interpreted"]
    print(f"LZMA {mode} guest runs=2 IL={totals[0]} x64={totals[1]} fallback=0 "
          f"output_sha256={hashlib.sha256(output if destination else result.stdout).hexdigest()} "
          f"managed_peak_bytes={peak} guest_ms={guest_ms} "
          f"elapsed_ms={1000*(time.monotonic()-before):.2f}", flush=True)


def diagnostic(stdout):
    # The runtimes render stack locations differently. Compare the entire
    # banner, exception class/message and catch suffix as well as the exact
    # ordered CLI method names and parameter types. Omit argument names,
    # runtime-specific offsets and module IDs from the comparison.
    lines = stdout.replace(b"\r\n", b"\n").split(b"\n")
    assert len(lines) >= 7 and lines[-1] == b"", lines
    assert lines[-2].endswith(b" Caught exception #1."), lines
    frames = []
    for line in lines[4:-1]:
        name = re.match(rb"^ +at ([^ (]+) *\(([^)]*)\)", line)
        assert name, line
        params = [arg.split()[0] for arg in name.group(2).split(b",") if arg.strip()]
        frames.append((name.group(1), params))
    return lines[:4], frames


def compare_error(runner, mono, env, exe, work, mode, args, data, message):
    start = time.monotonic()
    totals = [0, 0]
    peak = 0
    for engine in ("mono", "jit", "interp"):
        drive = work / (engine + "-" + mode)
        drive.mkdir()
        if data:
            (drive / args[-2]).write_bytes(data)
        # Disable inlining for the stack oracle. Otherwise a short method
        # that throws may have no independent frame in Mono's trace.
        cmd = ([mono, "--optimize=-inline"] if engine == "mono" else
               [runner, "--engine", engine, "--prefix", drive, "--stats", "--limit", "50000000"])
        result = subprocess.run([*cmd, exe, *args], cwd=drive, env=env, stdin=subprocess.DEVNULL,
                                capture_output=True, timeout=30)
        assert result.returncode == 1, (engine, args, result.stdout, result.stderr[-380:])
        observed = diagnostic(result.stdout)
        assert observed[0][-1] == message and observed[1], observed
        if data:
            assert (drive / args[-2]).read_bytes() == data, "input changed"
            output = drive / args[-1]
            if args[0] == "d":
                assert output.read_bytes() == b"", "decoder wrote data for an invalid archive"
            else:
                assert not output.exists(), "encoder created a file for an invalid option"
        if engine == "mono":
            assert not result.stderr
            reference = observed
            continue
        assert observed == reference, (engine, observed, reference)
        stats = json.loads(result.stderr)
        assert stats["exit_code"] == 1 and not stats["fallback"] and not stats["exceptions"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        assert bool(stats["interpreted"]) == (engine == "interp"), stats
        assert stats["managed_instructions"] and stats["managed_methods"], stats
        assert result.stdout.count(b" [IL_") == len(observed[1]), result.stdout
        peak = max(peak, stats["managed_peak_bytes"])
        totals[0] += stats["managed_instructions"]
        totals[1] += stats["jit_instructions"] + stats["interpreted"]
    print(f"LZMA {mode} guest runs=2 IL={totals[0]} x64={totals[1]} fallback=0 "
          f"managed_peak_bytes={peak} elapsed_ms={1000*(time.monotonic()-start):.2f}", flush=True)


def invalid_inputs(runner, mono, env, exe, work):
    compare_error(runner, mono, env, exe, work, "short", ["d", "short.lzma", "out.bin"],
                  b"bad", b"System.Exception: input .lzma is too short")
    # Property 255 is invalid. The rest is an ordinary 64 KiB dictionary
    # declaration followed by an uncompressed size of zero.
    compare_error(runner, mono, env, exe, work, "properties", ["d", "invalid.lzma", "out.bin"],
                  bytes((255, 0, 0, 1, 0)) + bytes(8), b"SevenZip.InvalidParamException: Invalid Parameter")
    compare_error(runner, mono, env, exe, work, "command", ["bogus"],
                  b"", b"System.Exception: Command line error")
    compare_error(runner, mono, env, exe, work, "switch", ["e", "-bogus", "src", "dst"],
                  b"z", b"System.Exception: Command line error")


def run(runner, prefix, scratch, sources):
    if not (prefix / "bin/mono-sgen").exists() or not sources.exists():
        print("Optional Mono compiler or publisher C# source package missing")
        return 77
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        work = Path(root)
        mono, env, exe, image = compile_cli(prefix, sources, work)
        original, packed = fixture()
        compare(runner, mono, env, exe, work, "usage", original, b"", [], None)
        compare(runner, mono, env, exe, work, "decode", original, packed,
                ["d", "source.lzma", "decoded.bin"], "decoded.bin")
        # A normal preset-6 stream declares an 8 MiB dictionary. It must
        # fit the same heap budget, without adjusting that budget per CLI.
        larger = lzma.compress(original, format=lzma.FORMAT_ALONE, preset=6)
        assert int.from_bytes(larger[1:5], "little") == 8 << 20
        compare(runner, mono, env, exe, work, "decode-8m", original, larger,
                ["d", "source.lzma", "decoded.bin"], "decoded.bin")
        compare(runner, mono, env, exe, work, "encode", original, original,
                ["e", "-d16", "source.bin", "encoded.lzma"], "encoded.lzma")
        invalid_inputs(runner, mono, env, exe, work)
        assert exe.read_bytes() == image, "runner altered the compiled executable"
    return 0


if __name__ == "__main__":
    sys.exit(run(*(Path(arg).resolve() for arg in sys.argv[1:])))
