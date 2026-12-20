"""Edit an owned file with the real portable x64 Notepad++ message loop."""
import argparse
from collections import deque
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("--engine", choices=("jit", "interp"), default="jit")
parser.add_argument("--portable", type=Path, default=root / "artifacts/win64/notepad")
parser.add_argument("--limit", type=int, default=200_000_000)
parser.add_argument("--tail", type=int, default=0, help="trace and show this many recent services")
parser.add_argument("--exercise", action="store_true", help="reopen, edit and save a second time")
parser.add_argument("--cache", action="store_true", help="reuse authenticated translations on reopen")
parser.add_argument("--timeout", type=int, default=90, help="wall clock limit for each launch")
args = parser.parse_args()
runner = args.runner.resolve(strict=True)
portable = args.portable.resolve()
digests = {
    "notepad++.exe": "5518ad65f576b993c48da1878bda83a62f7a101d246aefab472379ca8800390c",
    "disableNppAutoUpdate.xml": "bcca2933d5759768aef2c3721895b5a7269da31a2940247f12f40a2ac3e538ff",
    "doLocalConf.xml": "3ae00a975f3b7e6f0507e679e33b69f6c665908aab83deb2bdfd7250a404602f",
    "langs.model.xml": "fb2a98a1cd701cf5c05723e337666b786ed9d5cb5dbd6c93c11e0d5c80a8a671",
    "stylers.model.xml": "782c193c8a962d746735f7aa75c25ba3ecae5662e867cf27e4df60f906bdea38",
}
if not (portable / "notepad++.exe").is_file():
    print("Portable Notepad++ missing. Run scripts/win64/fetch-notepad.sh first.")
    raise SystemExit(77)
if args.cache and args.engine != "jit":
    parser.error("--cache requires --engine jit")


def check(condition, message):
    if not condition:
        raise SystemExit(message)


def launch(scratch, inserted, expected):
    prefix = scratch / "drive"
    document = prefix / "tmp" / "owned.txt"
    script = scratch / "input.txt"
    # Deliver characters to Scintilla, then the application's Save and Exit
    # commands. Nothing in the runner knows the application's command IDs.
    script.write_text(f"class=Scintilla text {inserted}\nmain command 41006\nmain command 41011\n",
                      encoding="utf-8")
    cmd = [runner, "--engine", args.engine, "--limit", str(args.limit), "--prefix", prefix,
           "--events", script, "--stats"]
    if args.tail:
        cmd.append("--trace")
    if args.cache:
        cmd.append("--cache")
    cmd.extend([prefix / "notepad++.exe", "-multiInst", "-noPlugin", "-nosession", "-notabbar",
                r"-settingsDir=C:\tmp", r"C:\tmp\owned.txt"])
    home = str(scratch / "home")
    env = {"HOME": home, "CFFIXED_USER_HOME": home, "TMPDIR": str(scratch / "tmp"), "LC_ALL": "C"}
    start = time.perf_counter()
    reports = []
    history = deque(maxlen=max(1, args.tail))
    with tempfile.TemporaryFile(dir=scratch) as trace:
        try:
            result = subprocess.run(cmd, env=env, cwd=scratch, stdin=subprocess.DEVNULL,
                                    stderr=trace, timeout=args.timeout, check=False)
            status = result.returncode
        except subprocess.TimeoutExpired:
            status = "timeout"
        elapsed = time.perf_counter() - start
        trace.seek(0)
        for line in trace:
            if line.startswith(b'{"host":'):
                reports.append(json.loads(line))
            else:
                history.append(line.decode("utf-8", "replace").rstrip()[:500])
    for event in history:
        print(event)
    actual = document.read_bytes() if document.is_file() else None
    print(f"elapsed={elapsed:.3f}s status={status} file={actual!r}", flush=True)
    check(len(reports) == 1, "missing or ambiguous engine report")
    stats = reports[0]
    fields = ("host", "exit_code", "jit_instructions", "interpreted", "fallback", "translations",
              "persistent_hits", "events", "pending_events", "windows", "paints", "messages",
              "callbacks", "services", "exceptions")
    print(json.dumps({key: stats[key] for key in fields}), flush=True)
    check(status == 0 and stats["exit_code"] == 0, "Notepad++ did not exit successfully")
    check(actual == expected, f"edited file mismatch, expected {expected!r}")
    check(stats["host"] == "arm64" and not stats["fallback"], "unexpected engine or fallback")
    jit = args.engine == "jit"
    check((stats["jit_instructions"] > 0) == jit and (stats["interpreted"] > 0) != jit,
          "requested guest engine did not execute the full program")
    check(stats["events"] == len(inserted.encode("utf-16le")) // 2 + 2 and not stats["pending_events"],
          "incomplete guest input")
    check(stats["windows"] >= 2 and stats["paints"] and stats["messages"] and stats["callbacks"],
          "missing window or paint activity")
    check(not stats["exceptions"], "unexpected guest exception")
    print("saved sha256=" + hashlib.sha256(actual).hexdigest())
    return stats


with tempfile.TemporaryDirectory(prefix="notepad-", dir=runner.parent) as temp:
    scratch = Path(temp)
    prefix = scratch / "drive"
    for folder in (prefix / "tmp", scratch / "tmp", scratch / "home"):
        folder.mkdir(parents=True)
    for name, digest in digests.items():
        local = prefix / name
        shutil.copyfile(portable / name, local)
        check(hashlib.sha256(local.read_bytes()).hexdigest() == digest, f"unexpected {name} digest")
    # The host writes the initial input once. Only the guest modifies the file.
    (prefix / "tmp" / "owned.txt").write_bytes(b"Guest file\r\n")
    launch(scratch, "First ", b"First Guest file\r\n")
    if args.exercise:
        second = launch(scratch, "Again ", b"Again First Guest file\r\n")
        if args.cache:
            check(second["persistent_hits"] > 0, "no cached translation was reused on reopen")
