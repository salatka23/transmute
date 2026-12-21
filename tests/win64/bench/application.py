"""Time the same SQL or JavaScript on matched official ARM64 and x64 releases.

The input, result and digest are fixed independently of either executable.
Every cold/warm pair uses a new guest prefix. Only the warm run may restore
translated code. Each measurement includes the entire process lifetime.
"""
import argparse
import hashlib
import json
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import tempfile

from paired import MODES, launch, summary, timeout

ROOT = Path(__file__).resolve().parents[3] / "artifacts/win64"
TOOLS = {
    "node": ("Node.js 24.24.0", "node/node.exe", "node",
             "48d1892809ac34d21aed7b21b3fbf6d6a4273b34a6637215e02f2d8fcefcb38e",
             "83f766c7d54f39f0f8f99bf6ae4364c1db505399c2fb270155d3d975d2789c37"),
    "sqlite": ("SQLite 3.55.0", "sqlite/sqlite3.exe", "sqlite3",
               "12fcfacba589ec810d824688074c7b5065e0f117378fc5a50a3816a9dc158b18",
               "795f7ab9f857e1d6189017f1cc3c5aa1f4866ab7691a2f7074e1371f03d806a3"),
}


def workload(program, count):
    # Use a full-period 32-bit LCG and independent arbitrary-precision
    # arithmetic to verify both tasks without consulting a reference engine.
    values = []
    x = 123
    for _ in range(count):
        values.append(x)
        x = (x*1664525 + 1013904223) & 0xffffffff
    if program == "sqlite":
        sql = f"""WITH RECURSIVE seq(i,v) AS (
          VALUES(0,123) UNION ALL
          SELECT i+1, (v*1664525+1013904223)&4294967295 FROM seq WHERE i+1<{count}
        )
        SELECT v%13 AS k,count(*),sum(v),min(v),max(v) FROM seq GROUP BY k ORDER BY k;"""
        output = []
        for k in range(13):
            group = [v for v in values if v % 13 == k]
            if group:
                output.append(f"{k}|{len(group)}|{sum(group)}|{min(group)}|{max(group)}\n")
        return ["-batch", "-bail", ":memory:", sql], "".join(output).encode("ascii")
    js = f"""const a=[];
      for(let i=0,x=123; i<{count}; ++i) {{
        a.push({{x,i}});
        x=(Math.imul(x,1664525)+1013904223)>>>0;
      }}
      a.sort((a,b)=>a.x-b.x);
      let h=2166136261;
      for (const p of a) h=Math.imul(h^p.i^p.x,16777619)>>>0;
      console.log(a.length,a[0].x,a[a.length-1].x,h);"""
    checksum = 2166136261
    for i, value in sorted(enumerate(values), key=lambda row: row[1]):
        checksum = (checksum ^ i ^ value) * 16777619 & 0xffffffff
    return ["-e", js], f"{count} {min(values)} {max(values)} {checksum}\n".encode("ascii")


def guest_stats(program, mode, stderr):
    stats = json.loads(stderr)
    jit = mode != "interp"
    if (stats["host"] != "arm64" or stats["exit_code"] or stats["fallback"] or
            stats["exceptions"] or stats["cache_rejected"] or not stats["services"] or
            bool(stats["interpreted"]) == jit or bool(stats["jit_instructions"]) != jit or
            bool(stats["native_links"]) != jit or (jit and stats["native_links"] >= stats["jit_blocks"]) or
            bool(stats["persistent_hits"]) != (mode == "warm") or
            (mode == "cold" and not stats["persistent_stores"]) or
            (program == "node" and jit and not stats["guest_jit_instructions"])):
        raise RuntimeError((mode, {k: v for k, v in stats.items() if k != "cpu"}))
    keys = ("jit_instructions", "interpreted", "fallback", "jit_blocks", "native_links", "translations",
            "guest_jit_instructions", "persistent_hits", "persistent_stores", "services",
            "workers", "code_bytes", "invalidations", "translation_retries")
    return {k: stats[k] for k in keys}


def group(host, env, program, runner, native, exe, args, expected, iteration):
    runs = {}
    with tempfile.TemporaryDirectory(dir=host, prefix="drive-") as temp:
        drive = Path(temp)
        for sub in ("Users/Transmute/AppData/Local", "Users/Transmute/AppData/Roaming",
                    "Windows/System32", "Temp"):
            (drive/sub).mkdir(parents=True)
        for i, mode in enumerate(MODES):
            pair = {}
            order = ["native", "windows"]
            if (iteration+i) % 2:
                order.reverse()
            for role in order:
                cmd = [native, *args]
                if role == "windows":
                    cmd = [runner, "--prefix", drive, "--env", r"HOME=C:\Users\Transmute",
                           "--limit", "2000000000", "--stats", "--engine",
                           "interp" if mode == "interp" else "jit"]
                    if mode != "interp":
                        cmd.append("--cache")
                    cmd += [exe, *args]
                data, out, err = launch(cmd, host, env)
                if out.replace(b"\r\n", b"\n") != expected or (role == "native" and err):
                    raise RuntimeError((program, role, mode, expected[:100], out[:100], err[-420:]))
                if role == "windows":
                    data.update(guest_stats(program, mode, err))
                pair[role] = data
            pair["order"] = order
            pair["percent"] = 100 * pair["native"]["ns"] / pair["windows"]["ns"]
            runs[mode] = pair
    return runs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runner", type=Path)
    parser.add_argument("program", choices=TOOLS)
    parser.add_argument("--native", type=Path)
    parser.add_argument("--exe", type=Path)
    parser.add_argument("--pairs", type=int, default=9)
    parser.add_argument("--count", type=int, default=4096)
    parser.add_argument("--check", action="store_true", help="verify one group without reporting performance")
    options = parser.parse_args()
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        parser.error("requires a native Apple Silicon process")
    if options.pairs < 7 or not 1 <= options.count <= 32768:
        parser.error("need at least seven pairs and 1..32768 records")
    name, pe, arm, pe_hash, arm_hash = TOOLS[options.program]
    runner = options.runner.resolve(strict=True)
    native = (options.native or ROOT / "bench" / arm).resolve()
    exe = (options.exe or ROOT / pe).resolve()
    for path, digest in ((native, arm_hash), (exe, pe_hash)):
        if not path.is_file() or hashlib.sha256(path.read_bytes()).hexdigest() != digest:
            parser.error(f"missing or incorrect benchmark executable {path}")
    if "arm64" not in subprocess.check_output(["/usr/bin/lipo", "-archs", native], text=True).split():
        parser.error("missing native arm64 slice")
    args, expected = workload(options.program, options.count)
    signal.signal(signal.SIGALRM, timeout)
    with tempfile.TemporaryDirectory(dir=runner.parent, prefix="cli-pairs-") as tmp:
        host = Path(tmp)
        for directory in ("home", "tmp"):
            (host / directory).mkdir()
        binary = host / "transmute-win64"
        shutil.copy2(runner, binary)
        env = dict(HOME=str(host/"home"), CFFIXED_USER_HOME=str(host/"home"),
                   LC_ALL="C", TMPDIR=str(host/"tmp"))

        def sample(i):
            return group(host, env, options.program, binary, native, exe, args, expected, i)

        baseline = sample(-1)
        if options.check:
            print(f"{name} verified {options.count} records, "
                  f"{baseline['warm']['windows']['persistent_hits']} restored blocks and zero fallback")
            return
        samples = [sample(i) for i in range(options.pairs)]
    print(json.dumps({"program": name, "records": options.count,
                      "input_sha256": hashlib.sha256("\0".join(args).encode()).hexdigest(),
                      "output_sha256": hashlib.sha256(expected).hexdigest(),
                      "runner_sha256": hashlib.sha256(runner.read_bytes()).hexdigest(),
                      "native_sha256": arm_hash, "windows_sha256": pe_hash,
                      "macos": platform.mac_ver()[0],
                      "summary": [summary(samples, mode) for mode in MODES], "samples": samples}, indent=2))


if __name__ == "__main__":
    main()
