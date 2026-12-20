"""Run an owned Unicode-path CommonJS application in official Windows x64 Node."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time

root = Path(__file__).resolve().parents[3]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("--engine", choices=("interp", "jit"), default="jit")
parser.add_argument("--exe", type=Path, default=root / "artifacts/win64/node/node.exe")
parser.add_argument("--limit", type=int, default=1_000_000_000)
parser.add_argument("--timeout", type=int, default=180)
args = parser.parse_args()
runner = args.runner.resolve(strict=True)
exe = args.exe.absolute()
if not exe.is_file():
    print("Node x64 missing. Run scripts/win64/fetch-node.sh first.")
    raise SystemExit(77)
digest = "48d1892809ac34d21aed7b21b3fbf6d6a4273b34a6637215e02f2d8fcefcb38e"
if hashlib.sha256(exe.read_bytes()).hexdigest() != digest:
    raise SystemExit("Unexpected Node executable digest.")

script = r"""
'use strict';
const fs = require('node:fs');
const path = require('node:path');
const draft = path.join(__dirname, 'чернова.txt');
const output = path.join(__dirname, 'Изход 🌍.txt');
const text = 'Transmute\nΚαλημέρα 世界 🌍\n';
fs.writeFileSync(draft, text, {encoding: 'utf8', flag: 'wx'});
const size = fs.statSync(draft).size;
fs.renameSync(draft, output);
if (fs.readFileSync(output, 'utf8') !== text) throw new Error('sync readback');
fs.promises.readFile(output, 'utf8').then(value => {
  if (value !== text) throw new Error('async readback');
  console.log(process.platform, process.arch, __filename, size, 'sync+async');
});
"""

with tempfile.TemporaryDirectory(prefix="node-files-", dir=runner.parent) as temp:
    host = Path(temp)
    prefix = host / "drive"
    app = prefix / "Temp/Данни Ω"
    profile = prefix / "Users/Transmute/AppData"
    for directory in (host / "home", host / "tmp", profile / "Local", profile / "Roaming",
                      app, prefix / "Windows/System32"):
        directory.mkdir(parents=True)
    (app / "Пример №1.cjs").write_text(script, encoding="utf-8")
    guest_script = r"C:\Temp\Данни Ω\Пример №1.cjs"
    data = "Transmute\nΚαλημέρα 世界 🌍\n".encode()
    expected = f"win32 x64 {guest_script} {len(data)} sync+async\n".encode()
    env = {"HOME": str(host / "home"), "CFFIXED_USER_HOME": str(host / "home"),
           "TMPDIR": str(host / "tmp"), "LC_ALL": "C"}
    cmd = [runner, "--engine", args.engine, "--limit", str(args.limit), "--prefix", prefix,
           "--env", r"HOME=C:\Users\Transmute", "--stats", exe, guest_script]
    started = time.perf_counter()
    result = subprocess.run(cmd, cwd=host, env=env, stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=args.timeout)
    ms = 1000 * (time.perf_counter() - started)
    metrics = [json.loads(line) for line in result.stderr.splitlines() if line.startswith(b'{"host":')]
    if len(metrics) != 1:
        raise SystemExit(f"missing runner counters, status={result.returncode} {result.stderr[-512:]!r}")
    stats = metrics[0]
    fields = ("host", "exit_code", "jit_instructions", "interpreted", "fallback", "services",
              "workers", "callbacks", "exceptions", "invalidations", "code_bytes",
              "guest_jit_blocks", "guest_jit_instructions", "translation_retries")
    print(f"Node files {args.engine} {ms:.2f} ms",
          json.dumps({key: stats[key] for key in fields}), flush=True)
    errors = b"\n".join(line for line in result.stderr.splitlines() if not line.startswith(b'{"host":'))
    if (result.returncode or stats["exit_code"] != 0 or errors.strip() or
            result.stdout.replace(b"\r\n", b"\n") != expected):
        raise SystemExit(f"expected {expected!r}, status={result.returncode} "
                         f"stdout={result.stdout[:256]!r} stderr={errors[-768:]!r}")
    if stats["host"] != "arm64" or not stats["workers"] or not stats["services"] or stats["fallback"]:
        raise SystemExit("unexpected execution counters")
    if args.engine == "jit" and (not stats["jit_instructions"] or stats["interpreted"] or
                                 not stats["guest_jit_blocks"] or not stats["guest_jit_instructions"]):
        raise SystemExit("missing native JIT or generated guest execution")
    if args.engine == "interp" and (not stats["interpreted"] or stats["jit_instructions"]):
        raise SystemExit("incomplete interpreter execution")
    if (app / "чернова.txt").exists() or (app / "Изход 🌍.txt").read_bytes() != data:
        raise SystemExit("incorrect files in guest prefix")
