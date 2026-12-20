"""Compile original C# on ARM64 and compare the unmodified PE with Mono and known answers."""

import json
import os
from pathlib import Path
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
        for mode in ("+", "-"):
            exe = work / (name+mode+".exe")
            subprocess.run([mono, mcs, "-noconfig", "-nostdlib", "-r:"+str(bcl / "mscorlib.dll"),
                            "-optimize"+mode, "-platform:x64", "-out:"+str(exe), source],
                           check=True, env=env, cwd=work, timeout=30)
            original = check_executable(exe)
            for case in cases:
                args = case["args"] if isinstance(case, dict) else case
                ref = subprocess.run([mono, exe, *args], env=env, cwd=work, timeout=10,
                                     stdin=subprocess.DEVNULL, capture_output=True)
                assert 0 <= ref.returncode < 125 and not ref.stderr, (args, ref)
                if isinstance(case, dict):
                    assert (ref.returncode, ref.stdout) == (case["exit"], case["stdout"].encode("utf-8")), (case, ref)
                expected = ref.stdout.replace(b"\n", b"\r\n")
                for engine in ("jit", "interp"):
                    p = subprocess.run([runner, "--engine", engine, "--prefix", work / engine,
                                        "--stats", exe, *args], cwd=work, timeout=10,
                                       stdin=subprocess.DEVNULL, capture_output=True)
                    if p.returncode != ref.returncode or p.stdout != expected:
                        raise AssertionError((name, mode, engine, args, p.returncode, p.stdout, expected, p.stderr[-280:]))
                    stats = json.loads(p.stderr)
                    assert stats["exit_code"] == ref.returncode and stats["host"] == "arm64", stats
                    assert stats["managed_instructions"] and stats["managed_methods"], stats
                    assert not stats["exceptions"] and not stats["fallback"], stats
                    assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
                    assert bool(stats["interpreted"]) == (engine == "interp"), stats
                    executions += 1
                    il += stats["managed_instructions"]
                    native += stats["jit_instructions"] + stats["interpreted"]
            assert original == exe.read_bytes(), "guest changed the compiler output"
    assert executions == len(cases)*4 > 0
    print(f"{name} compiler modes=2 guest runs={executions} IL={il} x64={native} "
          f"fallback=0 elapsed_ms={1000*(time.monotonic()-before):.2f}")
    return 0


if __name__ == "__main__":
    sys.exit(run(*(Path(p).resolve() for p in sys.argv[1:4]), sys.argv[4]))
