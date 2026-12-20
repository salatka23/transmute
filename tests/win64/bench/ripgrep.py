"""Launch-inclusive ARM64 vs Windows x64 search with paired, verified samples.

Use only when other builds and tests are paused. Each pair searches identical
bytes in a disposable prefix. Cold and warm refer to the translation cache,
never to the host filesystem cache. Both programs start anew for each sample.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import signal
import statistics
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[3]
VERSION = b"ripgrep 16.0.0 (rev 669cb4c755)"
PE_SHA = "a140ac0ec5346e6aa59e13bdb09f001237632bafcede54c13b885e08efcecf64"
PATTERN = r"needle-[0-9]{3}"
COMMON = ("--count-matches", "--no-filename", "--no-config", "--color", "never",
          "--threads", "1", "--mmap", PATTERN)
MODES = ("cold", "warm", "interp")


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


def timeout(*unused):
    raise TimeoutError("ripgrep exceeded its per-process time limit")


def launch(command, work, env):
    # wait4 gives this process's peak RSS. RUSAGE_CHILDREN would retain
    # the maximum from previous samples. Darwin reports ru_maxrss in bytes.
    with tempfile.TemporaryFile(dir=work) as out, tempfile.TemporaryFile(dir=work) as err:
        started = time.monotonic_ns()
        child = subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.DEVNULL,
                                 stdout=out, stderr=err)
        signal.alarm(120)
        try:
            _, status, usage = os.wait4(child.pid, 0)
            elapsed = time.monotonic_ns() - started
            child.returncode = os.waitstatus_to_exitcode(status)
        finally:
            signal.alarm(0)
            if child.returncode is None:
                child.kill()
                child.wait()
        out.seek(0)
        err.seek(0)
        stdout, stderr = out.read(), err.read()
    if child.returncode:
        raise RuntimeError((command[0], child.returncode, stdout[:128], stderr[-560:]))
    return {"ns": elapsed, "rss_bytes": usage.ru_maxrss}, stdout, stderr


def pair_group(root, data, expected, iteration, runner, native, exe, env):
    drive = root / f"drive-{iteration}"
    (drive / "Temp").mkdir(parents=True)
    (drive / "Windows/System32").mkdir(parents=True)
    filename = drive / "records.txt"
    filename.write_bytes(data)
    if filename.read_bytes() != data:
        raise RuntimeError("input mismatch")
    runs = {}
    for index, mode in enumerate(MODES):
        order = ["native", mode] if (index+iteration) % 2 == 0 else [mode, "native"]
        samples = {}
        for role in order:
            if role == "native":
                cmd = [native, *COMMON, filename]
            else:
                cmd = [runner, "--prefix", drive, "--stats", "--limit", "1000000000",
                       "--engine", "interp" if role == "interp" else "jit"]
                if role != "interp":
                    cmd.append("--cache")
                cmd += [exe, *COMMON, r"C:\records.txt"]
            sample, out, err = launch(cmd, root, env)
            if out != expected or (role == "native" and err):
                raise RuntimeError((role, expected, out[:120], err[-420:]))
            if role != "native":
                stats = json.loads(err)
                if (stats["host"] != "arm64" or stats["exit_code"] or stats["fallback"] or
                        stats["exceptions"] or stats["cache_rejected"] or stats["workers"] or
                        bool(stats["interpreted"]) != (role == "interp") or
                        bool(stats["jit_instructions"]) != (role != "interp") or
                        bool(stats["persistent_hits"]) != (role == "warm") or
                        (role == "cold" and not stats["persistent_stores"])):
                    raise RuntimeError((role, stats))
                keys = ("jit_instructions", "interpreted", "fallback", "jit_blocks", "translations",
                        "persistent_hits", "persistent_stores", "services", "code_bytes")
                sample.update({k: stats[k] for k in keys})
            samples[role] = sample
        runs[mode] = {"order": order, "native": samples["native"], "windows": samples[mode],
                      "percent": 100 * samples["native"]["ns"] / samples[mode]["ns"]}
    if filename.read_bytes() != data:
        raise RuntimeError("guest changed input")
    shutil.rmtree(drive)
    return runs


def summary(samples, mode):
    rows = [item[mode] for item in samples]
    med = statistics.median
    rates = [row["percent"] for row in rows]
    low, _, high = statistics.quantiles(rates, n=4, method="inclusive")
    return dict(mode=mode, pairs=len(rows), native_ms=med(r["native"]["ns"] for r in rows)/1e6,
                windows_ms=med(r["windows"]["ns"] for r in rows)/1e6, percent=med(rates),
                q1=low, q3=high, min_percent=min(rates), max_percent=max(rates),
                native_peak_bytes=max(r["native"]["rss_bytes"] for r in rows),
                windows_peak_bytes=max(r["windows"]["rss_bytes"] for r in rows),
                restored_median=med(r["windows"]["persistent_hits"] for r in rows),
                jit_total=sum(r["windows"]["jit_instructions"] for r in rows),
                interpreter_total=sum(r["windows"]["interpreted"] for r in rows),
                fallback_total=sum(r["windows"]["fallback"] for r in rows))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runner", type=Path)
    parser.add_argument("--native", type=Path, default=shutil.which("rg"))
    parser.add_argument("--exe", type=Path, default=ROOT / "artifacts/win64/ripgrep/rg.exe")
    parser.add_argument("--pairs", type=int, default=9)
    parser.add_argument("--lines", type=int, default=2048)
    parser.add_argument("--check", action="store_true", help="only verify the workflow and output")
    args = parser.parse_args()
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        parser.error("requires a native Apple Silicon process")
    if not args.native or not args.native.is_file() or not args.exe.is_file():
        parser.error("provide both native and Windows ripgrep 16.0.0 executables")
    if args.pairs < 7 or not 1 <= args.lines <= 65536:
        parser.error("need at least seven pairs and 1..65536 lines")
    native, exe, runner = (p.resolve(strict=True) for p in (args.native, args.exe, args.runner))
    if hashlib.sha256(exe.read_bytes()).hexdigest() != PE_SHA:
        parser.error("unexpected Windows ripgrep artifact")
    if "arm64" not in subprocess.check_output(["/usr/bin/lipo", "-archs", native], text=True).split():
        parser.error("native ripgrep has no arm64 slice")
    data, expected = corpus(args.lines)
    signal.signal(signal.SIGALRM, timeout)
    with tempfile.TemporaryDirectory(dir=runner.parent, prefix="rg-pairs-") as tmp:
        host = Path(tmp)
        for directory in ("home", "tmp", "version"):
            (host / directory).mkdir()
        binary = host / "transmute-win64"
        shutil.copy2(runner, binary)
        env = dict(HOME=str(host/"home"), CFFIXED_USER_HOME=str(host/"home"), LC_ALL="C", TMPDIR=str(host/"tmp"))
        for cmd in ([native, "--version"], [binary, "--prefix", host/"version", "--engine", "jit", exe, "--version"]):
            _, version, _ = launch(cmd, host, env)
            if version.splitlines()[0] != VERSION:
                parser.error(f"revision mismatch {version.splitlines()[0]!r}")
        baseline = pair_group(host, data, expected, -1, binary, native, exe, env)
        if args.check:
            print(f"verified {len(data)} bytes, {int(expected)} matches, "
                  f"{baseline['warm']['windows']['persistent_hits']} restored blocks and zero fallback")
            return
        samples = [pair_group(host, data, expected, i, binary, native, exe, env) for i in range(args.pairs)]
    print(json.dumps({"program": VERSION.decode(), "input_sha256": hashlib.sha256(data).hexdigest(),
                      "bytes": len(data), "matches": int(expected), "lines": args.lines,
                      "runner_sha256": hashlib.sha256(runner.read_bytes()).hexdigest(),
                      "native_sha256": hashlib.sha256(native.read_bytes()).hexdigest(),
                      "windows_sha256": PE_SHA, "macos": platform.mac_ver()[0],
                      "summary": [summary(samples, mode) for mode in MODES], "samples": samples}, indent=2))


if __name__ == "__main__":
    main()
