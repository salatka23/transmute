"""Run a real Windows Node Worker, SharedArrayBuffer and Atomics across two V8 isolates."""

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

def checksum(amount):
    value = 0x12345678
    for i in range(4096):
        value = ((value ^ (i + amount)) * 1664525 + 1013904223) & 0xFFFFFFFF
    return value


script = r"""
'use strict';
const {Worker, isMainThread, workerData, parentPort, threadId} = require('node:worker_threads');
const cells = new Int32Array(isMainThread ? new SharedArrayBuffer(16) : workerData);
function update(amount) {
  let hash = 0x12345678;
  for (let i = 0; i < 4096; ++i) {
    Atomics.add(cells, 1, amount);
    hash = (Math.imul(hash ^ (i + amount), 1664525) + 1013904223) >>> 0;
  }
  return hash;
}
if (isMainThread) {
  const worker = new Worker(__filename, {workerData: cells.buffer});
  let answer, parentHash, signalled = 0;
  worker.on('message', value => {
    if (value !== 'waiting') {
      answer = value;
      return;
    }
    // A cold isolate may deliver the message before its peer enters wait.
    // The notify count proves a real sleeping waiter was woken.
    const until = Date.now() + 20000;
    function wake() {
      if (Atomics.notify(cells, 0, 1) === 1) {
        ++signalled;
        parentHash = update(3);
      } else if (Date.now() < until) setImmediate(wake);
      else throw new Error('no waiting worker');
    }
    wake();
  });
  worker.on('exit', code => {
    if (code || !answer || !answer.different || signalled !== 1) throw new Error('worker protocol');
    console.log(process.platform, process.arch, answer.waited, signalled, answer.raced,
                parentHash, answer.hash, Atomics.load(cells, 1), Atomics.load(cells, 2));
  });
} else {
  if (Atomics.wait(cells, 0, 9, 0) !== 'not-equal' ||
      Atomics.wait(cells, 0, 0, 0) !== 'timed-out') throw new Error('wait preconditions');
  parentPort.postMessage('waiting');
  const waited = Atomics.wait(cells, 0, 0, 30000);
  const hash = update(5);
  const raced = Atomics.compareExchange(cells, 2, 0, 73);
  parentPort.postMessage({different: threadId > 0, waited, raced, hash});
}
"""

with tempfile.TemporaryDirectory(prefix="node-workers-", dir=runner.parent) as temp:
    host = Path(temp)
    prefix = host / "drive"
    app = prefix / "Temp/Workers Ω"
    profile = prefix / "Users/Transmute/AppData"
    for directory in (host / "home", host / "tmp", profile / "Local", profile / "Roaming",
                      app, prefix / "Windows/System32"):
        directory.mkdir(parents=True)
    (app / "isolate.cjs").write_text(script, encoding="utf-8")
    guest_script = r"C:\Temp\Workers Ω\isolate.cjs"
    expected = f"win32 x64 ok 1 0 {checksum(3)} {checksum(5)} {4096 * (3+5)} 73\n".encode()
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
    print(f"Node workers {args.engine} {ms:.2f} ms",
          json.dumps({key: stats[key] for key in fields}), flush=True)
    errors = b"\n".join(line for line in result.stderr.splitlines() if not line.startswith(b'{"host":'))
    if (result.returncode or stats["exit_code"] != 0 or errors.strip() or
            result.stdout.replace(b"\r\n", b"\n") != expected):
        raise SystemExit(f"expected {expected!r}, status={result.returncode} "
                         f"stdout={result.stdout[:256]!r} stderr={errors[-768:]!r}")
    if (stats["host"] != "arm64" or stats["workers"] < 6 or not stats["services"] or
            stats["fallback"] or stats["exceptions"]):
        raise SystemExit("unexpected execution counters")
    if args.engine == "jit" and (not stats["jit_instructions"] or stats["interpreted"] or
                                 not stats["guest_jit_blocks"] or not stats["guest_jit_instructions"]):
        raise SystemExit("missing native JIT or generated guest execution")
    if args.engine == "interp" and (not stats["interpreted"] or stats["jit_instructions"]):
        raise SystemExit("missing interpreter execution")
