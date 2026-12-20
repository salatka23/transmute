"""Open an owned ZIP in the unmodified x64 7-Zip File Manager, entirely offscreen."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import zipfile


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("installer", type=Path)
parser.add_argument("--engine", choices=("jit", "interp"), default="jit")
args = parser.parse_args()
runner = args.runner.resolve(strict=True)
if not args.installer.is_file():
    print("Optional x64 setup missing. Run scripts/win64/fetch-7zip-setup.sh before testing.")
    raise SystemExit(77)
digest = "9b697f65ecc2d9b0152f5ee96d72dde522a7827690349d9307935dacf40f42ec"
package = args.installer.read_bytes()
if hashlib.sha256(package).hexdigest() != digest:
    raise SystemExit("Unexpected 7-Zip setup digest")

with tempfile.TemporaryDirectory(prefix="7zip-gui-", dir=runner.parent) as temp:
    root = Path(temp)
    archive = root / "payload.7z"
    archive.write_bytes(package[45568:])
    binaries = root / "reference"
    binaries.mkdir()
    subprocess.run(["/usr/bin/tar", "-xf", archive, "-C", binaries, "7zFM.exe", "7z.dll"],
                   check=True, timeout=20)
    for name in ("7zFM.exe", "7z.dll"):
        source = binaries / name
        assert source.is_file() and not source.is_symlink()

    def open_archive(label, members, rows, *, suffix="", error=None):
        work = root / label
        home, prefix, events = work / "home", work / "drive", work / "events"
        home.mkdir(parents=True)
        app = prefix / "Apps/7-Zip"
        shutil.copytree(binaries, app)
        archive = prefix / "owned.zip"
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
            for path, data in members.items():
                z.writestr(path, data)
        original = hashlib.sha256(archive.read_bytes()).digest()
        script = [f"class=SysListView32 expect-row {index} {text}" for index, text in rows]
        script.append("main close")
        events.write_text("\n".join(script) + "\n", encoding="utf-8")
        env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), TMPDIR=str(home))
        cmd = [runner, "--engine", args.engine, "--limit", "12000000", "--stats",
               "--prefix", prefix, "--events", events, app / "7zFM.exe", r"C:\owned.zip" + suffix]
        start = time.perf_counter()
        result = subprocess.run(cmd, capture_output=True, timeout=15, stdin=subprocess.DEVNULL, env=env)
        elapsed = (time.perf_counter() - start) * 1000
        assert hashlib.sha256(archive.read_bytes()).digest() == original
        if error is not None:
            assert result.returncode == 125 and error in result.stderr, (label, result.stderr[-400:])
            return
        if result.returncode:
            raise SystemExit(f"{label} exited {result.returncode} {result.stderr[-450:]!r}")
        stats = json.loads(result.stderr)
        assert not result.stdout and stats["host"] == "arm64", stats
        assert stats["exit_code"] == stats["exceptions"] == stats["fallback"] == 0, stats
        assert stats["pending_events"] == 0 and stats["events"] == len(script), stats
        assert stats["workers"] >= 1 and stats["dll_attaches"] == stats["dll_detaches"] >= 1, stats
        assert stats["windows"] >= 11 and stats["paints"] and stats["callbacks"] >= 100, stats
        assert bool(stats["jit_instructions"]) == (args.engine == "jit"), stats
        assert bool(stats["interpreted"]) == (args.engine == "interp"), stats
        print(f"7zFM {args.engine} {label}, {elapsed:.2f} ms, verified {len(rows)} row labels",
              {k: stats[k] for k in ("jit_instructions", "interpreted", "fallback", "windows",
                                      "paints", "callbacks", "messages")}, flush=True)

    single = {"Ω-check.txt": b"owned file\n"}
    open_archive("single", single, [(0, "Ω-check.txt")])
    open_archive("mismatch", single, [(0, "wrong.txt")], error=b"list row text mismatch")
    open_archive("missing", single, [(7, "absent")], error=b"list row missing")
    nested = {"folder/02-π.txt": b"beta", "folder/01-Ω.txt": b"alpha",
              "folder/03-雪.txt": b"gamma", "other.txt": b"root"}
    open_archive("root", nested, [(0, "folder"), (1, "other.txt")])
    open_archive("nested", nested, [(0, "01-Ω.txt"), (1, "02-π.txt"), (2, "03-雪.txt")],
                 suffix="\\folder\\")
