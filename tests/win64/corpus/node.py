"""Run owned CLI cases with the pinned, unmodified Windows x64 Node executable."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time

digest = "48d1892809ac34d21aed7b21b3fbf6d6a4273b34a6637215e02f2d8fcefcb38e"
root = Path(__file__).resolve().parents[3]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("case", choices=("version", "eval", "v8", "wasm"))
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
if hashlib.sha256(exe.read_bytes()).hexdigest() != digest:
    raise SystemExit("Unexpected Node executable digest.")

if args.case == "version":
    command = ["--version"]
    expected = b"v24.24.0\n"
elif args.case == "eval":
    command = ["-e", "console.log(42)"]
    expected = b"42\n"
else:
    # Construct and repeatedly invoke an owned function using the real guest
    # engine. Compute the expected 32-bit result separately with Python ints.
    if args.case == "v8":
        js = 'const step = new Function("h","i","return Math.imul(h ^ i, 16777619) >>> 0");'
    else:
        # An original WebAssembly function with two i32 arguments. XOR the
        # operands and multiply by the signed LEB128 constant 16777619.
        js = """
const bytes = new Uint8Array([
  0,97,115,109,1,0,0,0,
  1,7,1,96,2,127,127,1,127,
  3,2,1,0,
  7,8,1,4,115,116,101,112,0,0,
  10,15,1,13,0,32,0,32,1,115,65,147,131,128,8,108,11
]);
const step = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports.step;
"""
    js += """
let h = 2166136261;
for (let i = 0; i < 50000; ++i) h = step(h, i) >>> 0;
Promise.resolve(h).then(value => console.log(process.platform, process.arch, value));
"""
    command = ["-e", js]
    checksum = 2166136261
    for i in range(50_000):
        checksum = ((checksum ^ i) * 16777619) & 0xFFFFFFFF
    expected = f"win32 x64 {checksum}\n".encode()

with tempfile.TemporaryDirectory(prefix="node-", dir=runner.parent) as temp:
    host = Path(temp)
    prefix = host / "drive"
    home = host / "home"
    scratch = host / "tmp"
    profile = prefix / "Users/Transmute/AppData"
    for directory in [home, scratch, profile / "Local", profile / "Roaming",
                      prefix / "Temp", prefix / "Windows/System32"]:
        directory.mkdir(parents=True)
    env = {"HOME": str(home), "CFFIXED_USER_HOME": str(home), "TMPDIR": str(scratch), "LC_ALL": "C"}
    cmd = [runner, "--engine", args.engine, "--limit", str(args.limit), "--prefix", prefix,
           "--env", r"HOME=C:\Users\Transmute", "--stats", exe, *command]
    start = time.perf_counter()
    result = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, timeout=args.timeout,
                            cwd=host, env=env)
    ms = 1000 * (time.perf_counter() - start)
    metrics = [json.loads(line) for line in result.stderr.splitlines() if line.startswith(b'{"host":')]
    if len(metrics) != 1:
        raise SystemExit(f"missing runner counters, status={result.returncode} {result.stderr[-512:]!r}")
    stats = metrics[0]
    fields = ("host", "exit_code", "jit_instructions", "interpreted", "fallback", "services",
              "workers", "callbacks", "exceptions", "invalidations", "code_bytes",
              "guest_jit_blocks", "guest_jit_instructions", "translation_retries")
    print(f"Node {args.case} {args.engine} {ms:.2f} ms",
          json.dumps({key: stats[key] for key in fields}), flush=True)
    errors = b"\n".join(line for line in result.stderr.splitlines() if not line.startswith(b'{"host":'))
    if (result.returncode or stats["exit_code"] != 0 or errors.strip() or
            result.stdout.replace(b"\r\n", b"\n") != expected):
        raise SystemExit(f"expected {expected!r}, status={result.returncode} "
                         f"stdout={result.stdout[:256]!r} stderr={errors[-512:]!r}")
    if stats["host"] != "arm64" or not stats["services"] or stats["fallback"]:
        raise SystemExit("unexpected execution counters")
    if args.engine == "jit" and (not stats["jit_instructions"] or stats["interpreted"]):
        raise SystemExit("JIT did not execute the full guest program")
    if args.case != "version" and not stats["workers"]:
        raise SystemExit("V8 guest worker execution missing")
    if args.engine == "jit" and args.case != "version":
        if not stats["guest_jit_blocks"] or not stats["guest_jit_instructions"]:
            raise SystemExit("V8 generated no executed guest code in private guest pages")
    if args.engine == "interp" and (not stats["interpreted"] or stats["jit_instructions"]):
        raise SystemExit("interpreter did not execute the full guest program")
