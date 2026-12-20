"""Cross-check managed arithmetic with independent Python values and a real x64 DLL."""

import json
import math
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def invoke(runner, image, mode, args, prefix, limit=100000, flags=()):
    cmd = [runner, "--engine", mode, "--stats", "--prefix", prefix,
           "--limit", str(limit), *flags, image, *args]
    p = subprocess.run(cmd, capture_output=True, timeout=15)
    records = [json.loads(line) for line in p.stderr.splitlines() if line.startswith(b"{")]
    if len(records) != 1:
        raise RuntimeError(f"{image.name} missing stats: {p.stderr[-300:]!r}")
    return p, records[0]


def verify(runner, directory, prefix):
    start = time.monotonic()
    work = total_il = x64 = 0
    for args in ([], ["0"], ["3"], ["9"], ["12"]):
        n = int(args[0]) if args else 6
        squares = n*(n+1)*(2*n+1)//6
        native = 11*n+61
        factorial = math.factorial(n)
        expected = f"Transmute λ {squares}\r\n{native}\r\n{factorial}\r\n".encode()
        code = (squares + native + factorial) & 127
        same = None
        for image in ("managed.exe", "managed-direct.exe"):
            for mode in ("jit", "interp"):
                p, stats = invoke(runner, directory / image, mode, args, prefix)
                if p.stdout != expected or p.returncode != code or stats["exit_code"] != code:
                    raise RuntimeError(f"{image} {mode} n={n}: rc={p.returncode} "
                                       f"stdout={p.stdout!r} stderr={p.stderr[-400:]!r}")
                native_ops = stats["jit_instructions"] if mode == "jit" else stats["interpreted"]
                other = stats["interpreted"] if mode == "jit" else stats["jit_instructions"]
                if native_ops < 2 or other or stats["fallback"]:
                    raise RuntimeError(f"{image} {mode}: missing native DLL execution or fallback")
                counts = tuple(stats["managed_"+key] for key in
                               ("instructions", "methods", "native_calls", "allocations"))
                if not all(counts) or counts[2] != 1 or (same is not None and counts != same):
                    raise RuntimeError(f"{image} {mode}: managed counters {counts}, expected {same}")
                same = counts
                work += 1
                total_il += counts[0]
                x64 += native_ops

    unicode_dir = Path(prefix) / "程序集 Ω"
    unicode_dir.mkdir()
    child = unicode_dir / "mixed app.exe"
    shutil.copyfile(directory / "managed-direct.exe", child)
    shutil.copyfile(directory / "bridge.dll", unicode_dir / "bridge.dll")
    expected = "Transmute λ 14\r\n94\r\n6\r\nα β 🚀\r\n".encode()
    for mode in ("interp", "jit"):
        raw = r'"C:\程序集 Ω\mixed app.exe" "3" "α β 🚀"'
        flags = ("--command-line", raw)
        p, stats = invoke(runner, child, mode, [], prefix, flags=flags)
        if p.returncode != 114 or p.stdout != expected or stats["fallback"]:
            raise RuntimeError(f"Unicode command line {mode}: {p.returncode} {p.stdout!r} {p.stderr[-300:]!r}")
        cost = stats["managed_instructions"] + stats["jit_instructions"] + stats["interpreted"]
        for limit in (cost, cost-1):
            p, limited = invoke(runner, child, mode, [], prefix, limit, flags)
            if limit == cost:
                if p.returncode != 114 or p.stdout != expected:
                    raise RuntimeError(f"exact shared budget {mode} cost={cost}: {p.stderr[-300:]!r}")
            elif p.returncode != 125 or b"instruction limit" not in p.stderr:
                raise RuntimeError(f"under-budget {mode} cost={cost}: {p.returncode} {p.stderr[-300:]!r}")
            if limited["fallback"]:
                raise RuntimeError("shared budget leaked into interpreter fallback")
        p, outer = invoke(runner, directory.parent / "managed_redirect.exe", mode, [], prefix,
                          flags=("--wait-children",))
        tree = outer["children"]
        if (p.returncode or p.stdout != expected or outer["fallback"] or tree["count"] != 1 or
                tree["missing"] or tree["fallback"] or tree["first_nonzero"] != 114):
            raise RuntimeError(f"guest pipe {mode}: {p.returncode} {p.stdout!r} {tree} {p.stderr[-240:]!r}")
        for arg, limit, error in (("100", 32, b"instruction limit"), ("-1", 500, b"array length"),
                                  ("12x", 500, b"integer format")):
            p, stats = invoke(runner, directory / "managed.exe", mode, [arg], prefix, limit)
            if p.returncode != 125 or error not in p.stderr or b"IL_" not in p.stderr or stats["fallback"]:
                raise RuntimeError(f"unhandled managed failure {mode}/{arg}: {p.stderr[-320:]!r}")
    print(f"managed PE cases={work} redirects=2 command_lines=2 budget_edges=4 failures=6 IL={total_il} x64={x64} fallback=0 "
          f"elapsed_ms={(time.monotonic()-start)*1000:.2f}")


if __name__ == "__main__":
    runner, root = map(Path, sys.argv[1:])
    with tempfile.TemporaryDirectory(dir=root) as prefix:
        verify(runner.resolve(), root.resolve(), prefix)
