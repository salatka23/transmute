"""Trace an unmodified portable Notepad++ in a disposable, headless guest."""
import argparse
from collections import deque
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("--engine", choices=("jit", "interp"), default="jit")
parser.add_argument("--limit", type=int, default=100_000_000)
parser.add_argument("--tail", type=int, default=8, help="number of recent guest services to show")
args = parser.parse_args()
runner = args.runner.resolve(strict=True)
portable = root / "artifacts/win64/notepad"
exe = portable / "notepad++.exe"
digest = "5518ad65f576b993c48da1878bda83a62f7a101d246aefab472379ca8800390c"
if not exe.is_file() or hashlib.sha256(exe.read_bytes()).hexdigest() != digest:
    raise SystemExit("Missing or unexpected Notepad++ binary. Run scripts/win64/fetch-notepad.sh first.")
with tempfile.TemporaryDirectory(prefix="notepad-", dir=runner.parent) as temp:
    scratch = Path(temp)
    prefix = scratch / "drive"
    directory = prefix / "tmp"
    home = scratch / "home"
    home.mkdir()
    directory.mkdir(parents=True)
    for name in ("disableNppAutoUpdate.xml", "doLocalConf.xml", "langs.model.xml", "stylers.model.xml", exe.name):
        shutil.copyfile(portable / name, prefix / name)
    document = directory / "owned.txt"
    document.write_bytes(b"Guest file\r\n")
    cmd = [runner, "--engine", args.engine, "--limit", str(args.limit), "--prefix", prefix,
           "--trace", "--stats", prefix / exe.name, "-multiInst", "-noPlugin", "-nosession",
           "-notabbar", r"-settingsDir=C:\tmp", r"C:\tmp\owned.txt"]
    env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home))
    start = time.perf_counter()
    with tempfile.TemporaryFile(dir=scratch) as trace:
        result = subprocess.run(cmd, env=env, stdin=subprocess.DEVNULL,
                                stderr=trace, timeout=180, check=False)
        trace.seek(0)
        history = deque(maxlen=max(0, args.tail))
        for line in trace:
            if line.startswith(b'{"host":'):
                stats = json.loads(line)
                fields = ["host", "exit_code", "jit_instructions", "interpreted", "fallback",
                          "translations", "windows", "messages", "callbacks", "services", "exceptions"]
                print(json.dumps({key: stats[key] for key in fields}))
            else:
                history.append(line.decode("utf-8", "replace").rstrip()[:500])
    for event in history:
        print(event)
    print(f"elapsed={time.perf_counter()-start:.3f}s process_status={result.returncode} "
          f"document_bytes={document.stat().st_size if document.exists() else 'absent'}")
    raise SystemExit(result.returncode)
