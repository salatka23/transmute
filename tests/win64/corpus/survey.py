"""Run unmodified Windows x64 command-line programs and check their output.

The programs come from scripts/win64/fetch-survey.sh. They span MSVC, MinGW,
Rust, Go and TinyCC toolchains, and were not used to develop the runtime
before this survey. Each case installs the programs under C:\\Apps in a fresh
prefix created by the runner, then compares stdout or produced files with
values computed independently on the host.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zlib

root = Path(__file__).resolve().parents[3]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("--engine", choices=("jit", "interp"), default="jit")
parser.add_argument("--programs", type=Path, default=root / "artifacts/win64/survey")
parser.add_argument("--ripgrep", type=Path, default=root / "artifacts/win64/ripgrep/rg.exe")
parser.add_argument("--keep", action="store_true", help="keep the prefix for inspection")
parser.add_argument("cases", nargs="*", help="run only these cases")
args = parser.parse_args()
runner = args.runner.resolve(strict=True)
programs = args.programs.absolute()
required = ["jq", "fd", "bat", "busybox", "fzf", "yq", "curl", "python312", "tcc", "uv", "zstd",
            "hyperfine", "delta"]
missing = [name for name in required if not (programs / name / ".complete").exists()]
if missing:
    print(f"survey programs missing ({', '.join(missing)}). Run scripts/win64/fetch-survey.sh first.")
    raise SystemExit(77)

blob = bytes((i * 7919) & 255 for i in range(1 << 20)) + b"x" * (1 << 20)
old, new = "one\ntwo\nthree\n", "one\n2\nthree\nfour\n"
unified = (b"--- old.txt\n+++ new.txt\n@@ -1,3 +1,4 @@\n one\n-two\n+2\n three\n+four\n")


def norm(data):
    return data.replace(b"\r\n", b"\n")


CASES = [
    # name, executable glob below C:\Apps, arguments, stdin, check(stdout, drive)
    ("jq", "jq/jq.exe", [".a|add"], b'{"a":[1,2,3]}', lambda o, d: o.strip() == b"6"),
    ("jq-filter", "jq/jq.exe", ["-c", "[.[]|select(.v>1)|{k:.k,d:(.v*2)}]|sort_by(.d)"],
     b'[{"k":"x","v":3},{"k":"y","v":1},{"k":"z","v":2}]',
     lambda o, d: o.strip() == b'[{"k":"z","d":4},{"k":"x","d":6}]'),
    ("fd", "fd/*/fd.exe", ["-t", "f", "--color", "never", ".", "data"], None,
     lambda o, d: sorted(o.decode().replace("\\", "/").split()) == ["data/a.txt", "data/c.yaml", "data/sub/b.rs"]),
    ("bat", "bat/*/bat.exe", ["--plain", "--color=never", "--paging=never", "data/a.txt"], None,
     lambda o, d: norm(o) == b"alpha\nbeta needle\ngamma\n"),
    ("busybox-echo", "busybox/busybox64.exe", ["echo", "hi"], None, lambda o, d: o.strip() == b"hi"),
    ("busybox-sort", "busybox/busybox64.exe", ["sort", "-r"], b"b\na\nc\n", lambda o, d: norm(o) == b"c\nb\na\n"),
    ("busybox-sh", "busybox/busybox64.exe", ["sh", "-c", "x=0; for i in 1 2 3 4; do x=$((x+i)); done; echo $x"],
     None, lambda o, d: o.strip() == b"10"),
    ("busybox-md5", "busybox/busybox64.exe", ["md5sum", "blob.bin"], None,
     lambda o, d: o.split()[0].decode() == hashlib.md5(blob).hexdigest()),
    ("busybox-cat", "busybox/busybox64.exe", ["cat"], b"line1\nline2\n", lambda o, d: o == b"line1\nline2\n"),
    ("busybox-ls", "busybox/busybox64.exe", ["ls", "data"], None, lambda o, d: o.split() == [b"a.txt", b"c.yaml", b"sub"]),
    ("fzf", "fzf/fzf.exe", ["--filter", "ndl"], b"apple\nneedle\nnoodle\n", lambda o, d: o.split()[:1] == [b"needle"]),
    ("yq", "yq/yq_windows_amd64.exe", [".a.b[1] + 40", "data/c.yaml"], None, lambda o, d: o.strip() == b"42"),
    ("curl-version", "curl/*/bin/curl.exe", ["--version"], None, lambda o, d: o.startswith(b"curl 8.24.0")),
    ("curl-file", "curl/*/bin/curl.exe", ["-s", "file:///C:/data/a.txt"], None,
     lambda o, d: norm(o) == b"alpha\nbeta needle\ngamma\n"),
    ("python-version", "python312/python.exe", ["-V"], None, lambda o, d: o.strip() == b"Python 3.12.8"),
    ("python-compute", "python312/python.exe",
     ["-c", "import hashlib,json,re;print(sum(i*i for i in range(200000)), hashlib.sha256(b'abc').hexdigest()[:8], "
            "json.dumps({'a':[1,2]}), re.sub(r'\\d+','#','a1b22'))"], None,
     lambda o, d: o.strip() == b'2666646666700000 ba7816bf {"a": [1, 2]} a#b#'),
    ("python-files", "python312/python.exe",
     ["-c", "import os;open('py.txt','w').write('x'*10);print(sorted(os.listdir('data')), os.path.getsize('py.txt'))"],
     None, lambda o, d: o.strip() == b"['a.txt', 'c.yaml', 'sub'] 10" and (d / "py.txt").read_bytes() == b"x" * 10),
    ("python-sqlite", "python312/python.exe",
     ["-c", "import sqlite3,zlib;c=sqlite3.connect(':memory:');c.execute('create table t(x)');"
            "c.executemany('insert into t values(?)',[(i,) for i in range(1000)]);"
            "print(c.execute('select sum(x) from t').fetchone()[0], zlib.crc32(b'transmute'))"], None,
     lambda o, d: o.split() == [b"499500", str(zlib.crc32(b"transmute")).encode()]),
    ("python-subprocess", "python312/python.exe",
     ["-c", "import subprocess,sys;r=subprocess.run([sys.executable,'-c','print(6*7)'],capture_output=True,text=True);"
            "print(r.returncode,r.stdout.strip())"], None, lambda o, d: o.split() == [b"0", b"42"]),
    ("tcc-version", "tcc/tcc/tcc.exe", ["-v"], None, lambda o, d: b"tcc version 0.9.27" in o),
    ("tcc-compile", "tcc/tcc/tcc.exe", ["hello.c", "-o", "hello.exe"], None, lambda o, d: (d / "hello.exe").is_file()),
    ("tcc-output", None, [], None, lambda o, d: o.strip() == b"tcc 499500"),
    ("uv", "uv/uv.exe", ["--version"], None, lambda o, d: o.startswith(b"uv 0.5.11")),
    ("zstd", "zstd/*/zstd.exe", ["-q", "-f", "-19", "blob.bin", "-o", "blob.zst"], None,
     lambda o, d: (d / "blob.zst").is_file() and (shutil.which("zstd") is None or subprocess.run(
         ["zstd", "-dc", str(d / "blob.zst")], capture_output=True).stdout == blob)),
    ("hyperfine", "hyperfine/*/hyperfine.exe", ["--version"], None, lambda o, d: o.startswith(b"hyperfine 1.19")),
    ("delta", "delta/*/delta.exe", ["--no-gitconfig", "--color-only"], unified, lambda o, d: b"four" in o and b"two" in o),
    ("rg-files", "ripgrep/rg.exe", ["--files", "--sort", "path", "data"], None,
     lambda o, d: o.replace(b"\\", b"/").split() == [b"data/a.txt", b"data/c.yaml", b"data/sub/b.rs"]),
]

work = Path(tempfile.mkdtemp(prefix="survey-", dir=runner.parent))
drive = work / "drive"
home = work / "home"
home.mkdir()
env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home))
# A new prefix is created by the runner itself, as a user would do.
subprocess.run([runner, "--prefix", drive, programs / "jq/jq.exe", "-n", "1"], env=env,
               capture_output=True, check=True, timeout=60)
for name in required:
    shutil.copytree(programs / name, drive / "Apps" / name, symlinks=True)
if args.ripgrep.is_file():
    (drive / "Apps/ripgrep").mkdir()
    shutil.copy2(args.ripgrep, drive / "Apps/ripgrep/rg.exe")
(drive / "data/sub").mkdir(parents=True)
(drive / "data/a.txt").write_text("alpha\nbeta needle\ngamma\n")
(drive / "data/sub/b.rs").write_text('fn main() { println!("needle"); }\n')
(drive / "data/c.yaml").write_text("a:\n  b: [1, 2, 3]\n  name: transmute\n")
(drive / "hello.c").write_text('#include <stdio.h>\nint main(void){int s=0;for(int i=0;i<1000;i++)s+=i;'
                               'printf("tcc %d\\n",s);return 0;}\n')
(drive / "blob.bin").write_bytes(blob)

failures, passed, skipped = [], 0, 0
for name, pattern, arguments, stdin, check in CASES:
    if args.cases and name not in args.cases:
        continue
    if pattern is None:  # run the program produced by the previous case
        image = drive / "hello.exe"
        if not image.is_file():
            skipped += 1
            continue
    else:
        found = sorted((drive / "Apps").glob(pattern))
        if not found:
            print(f"{name:18} SKIP (not installed)")
            skipped += 1
            continue
        image = found[0]
    command = [runner, "--engine", args.engine, "--stats", "--limit", str(10**13), "--prefix", drive,
               "--cwd", "C:\\", image, *arguments]
    try:
        run = subprocess.run(command, input=stdin, capture_output=True, cwd=work, env=env, timeout=240)
    except subprocess.TimeoutExpired:
        failures.append(name)
        print(f"{name:18} TIMEOUT")
        continue
    err = run.stderr.decode(errors="replace")
    stats = {}
    for line in err.splitlines():
        if line.startswith('{"host"'):
            stats = json.loads(line)
    reason = re.search(r"transmute-win64: (.*)", err)
    try:
        ok = run.returncode == 0 and check(run.stdout, drive)
    except Exception:  # a malformed output fails the case
        ok = False
    if ok and stats.get("fallback", 1) != 0:
        ok, reason = False, None
        err = f"fallback {stats.get('fallback')}"
    detail = f"{stats.get('jit_instructions', 0):>12} JIT, {stats.get('interpreted', 0):>12} interpreted"
    if ok:
        passed += 1
        print(f"{name:18} PASS  {detail}")
    else:
        failures.append(name)
        why = reason.group(1) if reason else err.strip().splitlines()[-1:] or ["no output"]
        print(f"{name:18} FAIL  exit {run.returncode}: {why if isinstance(why, str) else why[0]}")
        print("    stdout:", run.stdout[:300])

print(f"survey {args.engine}: {passed} passed, {len(failures)} failed, {skipped} skipped")
if not args.keep:
    shutil.rmtree(work, ignore_errors=True)
else:
    print("prefix kept at", drive)
raise SystemExit(1 if failures else 0)
