"""Run two official x64 Node processes with independent argv, cwd, environment and redirected streams."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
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


def compact(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


script = r"""
'use strict';
const {spawn} = require('node:child_process');
const path = require('node:path');
if (process.argv[2] === 'child') {
  let text = '';
  process.stdin.setEncoding('utf8');
  process.stdin.on('data', part => text += part);
  process.stdin.on('end', () => {
    const report = [process.platform, process.arch, process.cwd(), process.argv.slice(3),
                    process.env.TRANSMUTE_CHILD, process.env.TRANSMUTE_PARENT || '-', text];
    process.stdout.write(JSON.stringify(report));
    process.stderr.write('child stderr 世界');
    process.exitCode = 0x12345678;
  });
} else {
  const child = spawn(process.execPath, [__filename, 'child', 'two words', 'αβ', 'quote"ok', '末尾\\'], {
    env: {TRANSMUTE_CHILD: 'дете Ω', SystemRoot: 'C:\\Windows', TEMP: 'C:\\Temp'},
    cwd: path.join(__dirname, 'Работа Ω'), stdio: ['pipe', 'pipe', 'pipe'], windowsHide: true
  });
  let out = '', err = '';
  child.on('error', error => { throw error; });
  child.stdout.setEncoding('utf8');
  child.stderr.setEncoding('utf8');
  child.stdout.on('data', part => out += part);
  child.stderr.on('data', part => err += part);
  child.on('close', (code, signal) => console.log(JSON.stringify([code, signal, out, err])));
  child.stdin.write('hello ');
  child.stdin.end('from 親 🌍\n');
}
"""

with tempfile.TemporaryDirectory(prefix="node-spawn-", dir=runner.parent) as temp:
    host = Path(temp)
    prefix = host / "drive"
    app = prefix / "Temp/Parent Ω"
    profile = prefix / "Users/Transmute/AppData"
    for directory in (host / "home", host / "tmp", profile / "Local", profile / "Roaming",
                      app / "Работа Ω", prefix / "Windows/System32"):
        directory.mkdir(parents=True)
    (app / "spawn.cjs").write_text(script, encoding="utf-8")
    installed = prefix / "node.exe"
    shutil.copyfile(exe, installed)
    guest_script = r"C:\Temp\Parent Ω\spawn.cjs"
    child_out = compact(["win32", "x64", r"C:\Temp\Parent Ω\Работа Ω",
                         ["two words", "αβ", 'quote"ok', "末尾\\"], "дете Ω", "-", "hello from 親 🌍\n"])
    expected = (compact([0x12345678, None, child_out, "child stderr 世界"]) + "\n").encode()
    env = {"HOME": str(host / "home"), "CFFIXED_USER_HOME": str(host / "home"),
           "TMPDIR": str(host / "tmp"), "LC_ALL": "C"}
    cmd = [runner, "--engine", args.engine, "--limit", str(args.limit), "--prefix", prefix,
           "--env", "TRANSMUTE_PARENT=parent", "--stats", "--wait-children", installed, guest_script]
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
              "guest_jit_blocks", "guest_jit_instructions", "translation_retries", "children")
    print(f"Node spawn {args.engine} {ms:.2f} ms",
          json.dumps({key: stats[key] for key in fields}), flush=True)
    errors = b"\n".join(line for line in result.stderr.splitlines() if not line.startswith(b'{"host":'))
    if (result.returncode or stats["exit_code"] != 0 or errors.strip() or
            result.stdout.replace(b"\r\n", b"\n") != expected):
        raise SystemExit(f"expected {expected!r}, status={result.returncode} "
                         f"stdout={result.stdout[:256]!r} stderr={errors[-768:]!r}")
    if (stats["host"] != "arm64" or stats["workers"] < 5 or not stats["services"] or
            stats["fallback"] or stats["exceptions"]):
        raise SystemExit("unexpected execution counters")
    if args.engine == "jit" and (not stats["jit_instructions"] or stats["interpreted"] or
                                 not stats["guest_jit_blocks"] or not stats["guest_jit_instructions"]):
        raise SystemExit("missing native JIT or generated guest execution")
    if args.engine == "interp" and (not stats["interpreted"] or stats["jit_instructions"]):
        raise SystemExit("missing interpreter execution")
    tree = stats["children"]
    if (tree["count"] != 1 or tree["nonzero"] != 1 or tree["first_nonzero"] != 0x12345678 or
            tree["missing"] or tree["fallback"] or tree["exceptions"] or
            bool(tree["jit_instructions"]) != (args.engine == "jit") or
            bool(tree["interpreted"]) != (args.engine == "interp")):
        raise SystemExit("child report or execution failure")
