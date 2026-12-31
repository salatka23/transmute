"""Time the same SQL or JavaScript on matched official ARM64 and x64 releases.

The input, result and digest are fixed independently of either executable.
Every cold/warm pair uses a new guest prefix. Only the warm run may restore
translated code. Each measurement includes the entire process lifetime.

--base times a second runner against the first in alternating order. The
TRANSMUTE_* settings below reach every guest run and are part of the report.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import shutil
import signal
import statistics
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


# Runner settings that select a code path. Nothing else of the caller's
# environment reaches a sample.
SETTINGS = ("TRANSMUTE_TSO", "TRANSMUTE_FLAT_MEMORY", "TRANSMUTE_CHAIN_LIMIT",
            "TRANSMUTE_CHAIN_HOPS", "TRANSMUTE_WIN64_OPT", "TRANSMUTE_GUARD_WINDOW")
COMPARED = ("cold", "warm")  # the interpreter takes too long to compare runners with
COUNTERS = ("jit_instructions", "interpreted", "fallback", "jit_blocks", "native_links", "translations",
            "persistent_hits", "persistent_stores", "services", "code_bytes")


def add_options(parser):
    parser.add_argument("--pairs", type=int, default=9)
    parser.add_argument("--check", action="store_true", help="verify one group without reporting performance")
    parser.add_argument("--base", type=Path, help="another runner to alternate with, for a comparison")
    parser.add_argument("--json", type=Path, help="write the report here and print a short table")
    parser.add_argument("--profile", type=Path, metavar="DIR",
                        help="also make one untimed cold/warm run with --profile and keep its reports here")


def environment(host):
    for directory in ("home", "tmp"):
        (host / directory).mkdir()
    settings = {name: os.environ[name] for name in SETTINGS if name in os.environ}
    env = dict(HOME=str(host/"home"), CFFIXED_USER_HOME=str(host/"home"),
               LC_ALL="C", TMPDIR=str(host/"tmp"), **settings)
    return env, settings


def copy_runner(host, role, runner):
    (host / role).mkdir()
    return shutil.copy2(runner, host / role / "transmute-win64")


def links_expected(settings):
    """Whether blocks must link natively, or None where it depends on the program."""
    if settings.get("TRANSMUTE_FLAT_MEMORY", "").startswith("0"):
        return True  # the chain settings apply to flat memory only
    limit = int(settings.get("TRANSMUTE_CHAIN_LIMIT", "16384"), 0)
    if int(settings.get("TRANSMUTE_CHAIN_HOPS", "1024"), 0) <= 1 or limit <= 1:
        return False
    return True if limit >= 128 else None


def engine_ok(stats, mode, settings):
    """The counters fit the engine, the cache state and the settings asked for."""
    jit = mode != "interp"
    tso = settings.get("TRANSMUTE_TSO", "").startswith("1")
    links = jit and links_expected(settings)
    # Ordered-mode persistent caching was added in Wave 2; allow base runners
    # without it and candidate runners with it under TRANSMUTE_TSO=1.
    cache_hits_ok = True if tso else (bool(stats["persistent_hits"]) == (mode == "warm"))
    cache_stores_ok = True if tso else (mode != "cold" or bool(stats["persistent_stores"]))
    return (stats["host"] == "arm64" and not stats["exit_code"] and not stats["fallback"] and
            not stats["exceptions"] and not stats["cache_rejected"] and
            bool(stats["interpreted"]) != jit and bool(stats["jit_instructions"]) == jit and
            (links is None or bool(stats["native_links"]) == links) and
            (not jit or stats["native_links"] < stats["jit_blocks"]) and
            cache_hits_ok and cache_stores_ok)


def compare_group(host, prepare, run, iteration):
    """One AB or BA pair of runners per cache state, with one native run beside it."""
    runs = {}
    with tempfile.TemporaryDirectory(dir=host, prefix="drive-") as temp:
        drives = {role: Path(temp) / role for role in ("native", "base", "candidate")}
        for drive in drives.values():
            prepare(drive)
        for i, mode in enumerate(COMPARED):
            order = ["base", "candidate"]
            if (iteration+i) % 2:
                order.reverse()
            order.insert(0 if iteration//2 % 2 else 2, "native")
            pair = {role: run(role, mode, drives[role]) for role in order}
            pair["order"] = order
            pair["speedup"] = pair["base"]["ns"] / pair["candidate"]["ns"]
            runs[mode] = pair
    return runs


def compare_summary(samples, mode):
    """Median base/candidate time, above 1 when the candidate is faster."""
    rows = [item[mode] for item in samples]
    med = statistics.median
    ratios = [row["speedup"] for row in rows]
    rng = random.Random(1)
    medians = sorted(med(rng.choices(ratios, k=len(ratios))) for _ in range(10000))
    result = dict(mode=mode, pairs=len(rows), speedup=med(ratios), ci95=[medians[249], medians[9749]],
                  min_speedup=min(ratios), max_speedup=max(ratios),
                  native_ms=med(r["native"]["ns"] for r in rows)/1e6)
    for role in ("base", "candidate"):
        result[role] = dict(ms=med(r[role]["ns"] for r in rows)/1e6,
                            percent=med(100*r["native"]["ns"]/r[role]["ns"] for r in rows),
                            peak_bytes=max(r[role]["rss_bytes"] for r in rows),
                            counters={key: med(r[role][key] for r in rows) for key in COUNTERS})
    return result


def profile_run(host, prepare, run, directory, name, settings):
    """Untimed: the profile's own clock reads would distort a sample."""
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=host, prefix="drive-") as temp:
        prepare(Path(temp) / "guest")
        for mode in COMPARED:
            path = directory.resolve() / f"{name}-{mode}.json"
            run("candidate", mode, Path(temp) / "guest", [f"--profile={path}"])
            seen = json.loads(path.read_text())["environment"]
            if seen != settings:
                raise RuntimeError(("the runner saw other settings", seen, settings))


def report(document, path):
    if not path:
        print(json.dumps(document, indent=2))
        return
    path.write_text(json.dumps(document, indent=2) + "\n")
    for row in document["summary"]:
        if "speedup" in row:
            low, high = row["ci95"]
            print(f"{row['mode']:7} base {row['base']['ms']:9.2f} ms  candidate {row['candidate']['ms']:9.2f} ms  "
                  f"speedup {row['speedup']:.4f} [{low:.4f}, {high:.4f}]")
        else:
            print(f"{row['mode']:7} native {row['native_ms']:9.2f} ms  windows {row['windows_ms']:9.2f} ms  "
                  f"{row['percent']:.1f}% of native")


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


def guest_stats(program, mode, stderr, settings):
    stats = json.loads(stderr)
    if (not engine_ok(stats, mode, settings) or not stats["services"] or
            (program == "node" and mode != "interp" and not stats["guest_jit_instructions"])):
        raise RuntimeError((mode, settings, {k: v for k, v in stats.items() if k != "cpu"}))
    keys = COUNTERS + ("guest_jit_instructions", "workers", "invalidations", "translation_retries")
    return {k: stats[k] for k in keys}


def prepare(drive):
    for sub in ("Users/Transmute/AppData/Local", "Users/Transmute/AppData/Roaming",
                "Windows/System32", "Temp"):
        (drive/sub).mkdir(parents=True)


def group(host, run, iteration):
    runs = {}
    with tempfile.TemporaryDirectory(dir=host, prefix="drive-") as temp:
        drive = Path(temp)
        prepare(drive)
        for i, mode in enumerate(MODES):
            order = ["native", "windows"]
            if (iteration+i) % 2:
                order.reverse()
            pair = {role: run(role, mode, drive) for role in order}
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
    parser.add_argument("--count", type=int, default=4096)
    add_options(parser)
    options = parser.parse_args()
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        parser.error("requires a native Apple Silicon process")
    if options.pairs < 7 or not 1 <= options.count <= 32768:
        parser.error("need at least seven pairs and 1..32768 records")
    name, pe, arm, pe_hash, arm_hash = TOOLS[options.program]
    runner = options.runner.resolve(strict=True)
    base = options.base.resolve(strict=True) if options.base else None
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
        env, settings = environment(host)
        runners = {"candidate": copy_runner(host, "candidate", runner)}
        runners["windows"] = runners["candidate"]
        if base:
            runners["base"] = copy_runner(host, "base", base)

        def run(role, mode, drive, extra=()):
            cmd = [native, *args]
            if role != "native":
                cmd = [runners[role], "--prefix", drive, "--env", r"HOME=C:\Users\Transmute",
                       "--limit", "2000000000", "--stats", *extra, "--engine",
                       "interp" if mode == "interp" else "jit"]
                if mode != "interp":
                    cmd.append("--cache")
                cmd += [exe, *args]
            data, out, err = launch(cmd, host, env)
            if out.replace(b"\r\n", b"\n") != expected or (role == "native" and err):
                raise RuntimeError((options.program, role, mode, expected[:100], out[:100], err[-420:]))
            if role != "native":
                data.update(guest_stats(options.program, mode, err, settings))
            return data

        def sample(i):
            return compare_group(host, prepare, run, i) if base else group(host, run, i)

        baseline = sample(-1)
        if options.profile:
            profile_run(host, prepare, run, options.profile, options.program, settings)
        if options.check:
            print(f"{name} verified {options.count} records, "
                  f"{baseline['warm']['candidate' if base else 'windows']['persistent_hits']} "
                  "restored blocks and zero fallback")
            return
        samples = [sample(i) for i in range(options.pairs)]
    document = {"program": name, "records": options.count, "settings": settings,
                "input_sha256": hashlib.sha256("\0".join(args).encode()).hexdigest(),
                "output_sha256": hashlib.sha256(expected).hexdigest(),
                "runner_sha256": hashlib.sha256(runner.read_bytes()).hexdigest(),
                "native_sha256": arm_hash, "windows_sha256": pe_hash,
                "macos": platform.mac_ver()[0]}
    if base:
        document["base_sha256"] = hashlib.sha256(base.read_bytes()).hexdigest()
        document["same_binary"] = document["base_sha256"] == document["runner_sha256"]
        document["summary"] = [compare_summary(samples, mode) for mode in COMPARED]
    else:
        document["summary"] = [summary(samples, mode) for mode in MODES]
    report(document | {"samples": samples}, options.json)


if __name__ == "__main__":
    main()
