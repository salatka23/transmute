"""Redirection, text/binary mode and explicit CRT exit buffering."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(prefix="stdio-exit-", dir=scratch) as root:
        total = 0
        start = time.perf_counter()
        for case in range(3):
            prefix = Path(root) / str(case)
            run = subprocess.run([runner.resolve(), "--engine", mode, "--stats", "--arg", str(case),
                                  "--prefix", prefix.resolve(), fixture.resolve()],
                                 cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=8)
            errors, sep, metrics = run.stderr.rpartition(b'{"host":')
            expected = f"hello {case}\r\nline\r\nbinary\n".encode()
            if run.returncode != 17 or run.stdout != expected or errors != (b"" if case else b"tail\r\n"):
                raise SystemExit(f"{mode} case {case} status={run.returncode} stdout={run.stdout!r} "
                                 f"stderr={errors[-192:]!r} {metrics[-180:]!r}")
            saved = (prefix / "output-Ω.txt").read_bytes()
            if saved != (b"" if case else b"value 71\r\ntwo\r\n"):
                raise SystemExit(f"{mode} case {case} incorrect CRT flush {saved!r}")
            stats = json.loads(sep + metrics)
            if (stats["exit_code"] != 17 or stats["host"] != "arm64" or stats["exceptions"] or
                    stats["fallback"] or bool(stats["jit_instructions"]) != (mode == "jit") or
                    bool(stats["interpreted"]) != (mode == "interp")):
                raise SystemExit("invalid engine counters")
            total += stats["jit_instructions"] + stats["interpreted"]
        print(f"stdio {mode} 3 exits, {total} guest ops, {1000*(time.perf_counter()-start):.2f} ms")
