"""Launch-inclusive ARM64 vs Windows x64 search with paired, verified samples.

Use only when other builds and tests are paused. Each pair searches identical
bytes in a disposable prefix. Cold and warm refer to the translation cache,
never to the host filesystem cache. Both programs start anew for each sample.
application.py documents --base and the TRANSMUTE_* settings.
"""
import argparse
import hashlib
import json
from pathlib import Path
import platform
import re
import shutil
import signal
import subprocess
import tempfile
from application import (COMPARED, COUNTERS, add_options, compare_group, compare_summary, copy_runner,
                         engine_ok, environment, profile_run, report)
from paired import MODES, launch, summary, timeout

ROOT = Path(__file__).resolve().parents[3]
VERSION = b"ripgrep 16.0.0 (rev 669cb4c755)"
PE_SHA = "a140ac0ec5346e6aa59e13bdb09f001237632bafcede54c13b885e08efcecf64"
PATTERN = r"needle-[0-9]{3}"
COMMON = ("--count-matches", "--no-filename", "--no-config", "--color", "never",
          "--threads", "1", "--mmap", PATTERN)


def corpus(lines):
    pieces = []
    for i in range(lines):
        tag = f"needle-{i%1000:03d}" if i % 53 == 0 else "needle-0x1"
        second = "needle-931" if i % 101 == 0 else "unused-111"
        pieces.append(f"{i:08d} {tag} {second} Ω directory/資料/line-{i%23:02}.txt\n")
    data = "".join(pieces).encode("utf-8")
    count = sum(1 for _ in re.finditer(PATTERN.encode(), data))
    if count != (lines+52)//53 + (lines+100)//101:
        raise ValueError("the two independent corpus checks disagree")
    return data, str(count).encode() + b"\n"


def pair_group(root, prepare, run, iteration):
    drive = root / f"drive-{iteration}"
    prepare(drive)
    runs = {}
    for index, mode in enumerate(MODES):
        order = ["native", mode] if (index+iteration) % 2 == 0 else [mode, "native"]
        samples = {role: run("native" if role == "native" else "windows", mode, drive) for role in order}
        runs[mode] = {"order": order, "native": samples["native"], "windows": samples[mode],
                      "percent": 100 * samples["native"]["ns"] / samples[mode]["ns"]}
    shutil.rmtree(drive)
    return runs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runner", type=Path)
    parser.add_argument("--native", type=Path, default=shutil.which("rg"))
    parser.add_argument("--exe", type=Path, default=ROOT / "artifacts/win64/ripgrep/rg.exe")
    parser.add_argument("--lines", type=int, default=2048)
    add_options(parser)
    args = parser.parse_args()
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        parser.error("requires a native Apple Silicon process")
    if not args.native or not args.native.is_file() or not args.exe.is_file():
        parser.error("provide both native and Windows ripgrep 16.0.0 executables")
    if args.pairs < 7 or not 1 <= args.lines <= 65536:
        parser.error("need at least seven pairs and 1..65536 lines")
    native, exe, runner = (p.resolve(strict=True) for p in (args.native, args.exe, args.runner))
    base = args.base.resolve(strict=True) if args.base else None
    if hashlib.sha256(exe.read_bytes()).hexdigest() != PE_SHA:
        parser.error("unexpected Windows ripgrep artifact")
    if "arm64" not in subprocess.check_output(["/usr/bin/lipo", "-archs", native], text=True).split():
        parser.error("native ripgrep has no arm64 slice")
    data, expected = corpus(args.lines)
    signal.signal(signal.SIGALRM, timeout)
    with tempfile.TemporaryDirectory(dir=runner.parent, prefix="rg-pairs-") as tmp:
        host = Path(tmp)
        env, settings = environment(host)
        runners = {"candidate": copy_runner(host, "candidate", runner)}
        runners["windows"] = runners["candidate"]
        if base:
            runners["base"] = copy_runner(host, "base", base)
        (host / "version").mkdir()
        for cmd in ([native, "--version"], [runners["candidate"], "--prefix", host/"version", "--engine", "jit",
                                            exe, "--version"]):
            _, version, _ = launch(cmd, host, env)
            if version.splitlines()[0] != VERSION:
                parser.error(f"revision mismatch {version.splitlines()[0]!r}")

        def prepare(drive):
            (drive / "Temp").mkdir(parents=True)
            (drive / "Windows/System32").mkdir(parents=True)
            (drive / "records.txt").write_bytes(data)

        def run(role, mode, drive, extra=()):
            filename = drive / "records.txt"
            cmd = [native, *COMMON, filename]
            if role != "native":
                cmd = [runners[role], "--prefix", drive, "--stats", "--limit", "1000000000", *extra,
                       "--engine", "interp" if mode == "interp" else "jit"]
                if mode != "interp":
                    cmd.append("--cache")
                cmd += [exe, *COMMON, r"C:\records.txt"]
            sample, out, err = launch(cmd, host, env)
            if out != expected or (role == "native" and err):
                raise RuntimeError((role, mode, expected, out[:120], err[-420:]))
            if filename.read_bytes() != data:
                raise RuntimeError("guest changed input")
            if role != "native":
                stats = json.loads(err)
                if not engine_ok(stats, mode, settings) or stats["workers"]:
                    raise RuntimeError((role, mode, settings, stats))
                sample.update({k: stats[k] for k in COUNTERS})
            return sample

        def group(i):
            return compare_group(host, prepare, run, i) if base else pair_group(host, prepare, run, i)

        baseline = group(-1)
        if args.profile:
            profile_run(host, prepare, run, args.profile, f"ripgrep-{args.lines}", settings)
        if args.check:
            print(f"verified {len(data)} bytes, {int(expected)} matches, "
                  f"{baseline['warm']['candidate' if base else 'windows']['persistent_hits']} "
                  "restored blocks and zero fallback")
            return
        samples = [group(i) for i in range(args.pairs)]
    document = {"program": VERSION.decode(), "input_sha256": hashlib.sha256(data).hexdigest(),
                "bytes": len(data), "matches": int(expected), "lines": args.lines, "settings": settings,
                "runner_sha256": hashlib.sha256(runner.read_bytes()).hexdigest(),
                "native_sha256": hashlib.sha256(native.read_bytes()).hexdigest(),
                "windows_sha256": PE_SHA, "macos": platform.mac_ver()[0]}
    if base:
        document["base_sha256"] = hashlib.sha256(base.read_bytes()).hexdigest()
        document["same_binary"] = document["base_sha256"] == document["runner_sha256"]
        document["summary"] = [compare_summary(samples, mode) for mode in COMPARED]
    else:
        document["summary"] = [summary(samples, mode) for mode in MODES]
    report(document | {"samples": samples}, args.json)


if __name__ == "__main__":
    main()
