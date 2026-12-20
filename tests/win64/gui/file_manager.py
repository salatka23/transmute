"""Open an owned ZIP in the unmodified x64 7-Zip File Manager, entirely offscreen."""
import argparse
import hashlib
import io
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

    def image(members):
        output = io.BytesIO()
        with zipfile.ZipFile(output, "w") as z:
            for path, data in members.items():
                info = zipfile.ZipInfo(path, date_time=(2001, 2, 3, 4, 5, 6))
                z.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED)
        return output.getvalue()

    def rows(*names):
        return [f"class=SysListView32 expect-row {index} {text}" for index, text in enumerate(names)]

    def key(vk):
        return [f"class=SysListView32 keydown {vk}", f"class=SysListView32 keyup {vk}"]

    def open_archive(label, original, commands, *, suffix="", error=None, updated=None):
        work = root / label
        home, prefix, events = work / "home", work / "drive", work / "events"
        home.mkdir(parents=True)
        app = prefix / "Apps/7-Zip"
        shutil.copytree(binaries, app)
        archive = prefix / "owned.zip"
        archive.write_bytes(original)
        checks = sum(" expect-row " in command for command in commands)
        script = [*commands, "main close"]
        typing = "focus text "
        count = sum(len(command[len(typing):].encode("utf-16-le")) // 2
                    if command.startswith(typing) else 1 for command in script)
        events.write_text("\n".join(script) + "\n", encoding="utf-8")
        env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), TMPDIR=str(home))
        cmd = [runner, "--engine", args.engine, "--limit", "12000000", "--stats",
               "--prefix", prefix, "--events", events, app / "7zFM.exe", r"C:\owned.zip" + suffix]
        start = time.perf_counter()
        result = subprocess.run(cmd, capture_output=True, timeout=15, stdin=subprocess.DEVNULL, env=env)
        elapsed = (time.perf_counter() - start) * 1000
        assert archive.is_file() and not archive.is_symlink()
        if updated is None:
            assert archive.read_bytes() == original, label
        if error is not None:
            assert result.returncode == 125 and error in result.stderr, (label, result.stderr[-400:])
            return
        if result.returncode:
            raise SystemExit(f"{label} exited {result.returncode} {result.stderr[-450:]!r}")
        stats = json.loads(result.stderr)
        assert not result.stdout and stats["host"] == "arm64", stats
        assert stats["exit_code"] == stats["exceptions"] == stats["fallback"] == 0, stats
        assert stats["pending_events"] == 0 and stats["events"] == count, stats
        assert stats["workers"] >= 1 and stats["dll_attaches"] == stats["dll_detaches"] >= 1, stats
        assert stats["windows"] >= 11 and stats["paints"] and stats["callbacks"] >= 100, stats
        assert bool(stats["jit_instructions"]) == (args.engine == "jit"), stats
        assert bool(stats["interpreted"]) == (args.engine == "interp"), stats
        if updated is not None:
            assert stats["workers"] >= 2 and archive.read_bytes() != original, stats
            # Verify CRCs, no missing or duplicate members, and both file bodies
            # with a decoder independent of the guest's own archive handlers.
            with zipfile.ZipFile(archive) as z:
                assert sorted(z.namelist()) == sorted(updated) and z.testzip() is None
                for path, data in updated.items():
                    assert hashlib.sha256(z.read(path)).digest() == hashlib.sha256(data).digest()
        print(f"7zFM {args.engine} {label}, {elapsed:.2f} ms, verified {checks} row labels",
              {k: stats[k] for k in ("jit_instructions", "interpreted", "fallback", "windows",
                                      "paints", "callbacks", "messages")}, flush=True)
        return archive.read_bytes()

    single = image({"Ω-check.txt": b"owned file\n"})
    open_archive("single", single, rows("Ω-check.txt"))
    open_archive("mismatch", single, rows("wrong.txt"), error=b"list row text mismatch")
    open_archive("missing", single, ["class=SysListView32 expect-row 7 absent"],
                 error=b"list row missing")
    nested = image({"folder/02-π.txt": b"beta", "folder/01-Ω.txt": b"alpha",
                    "folder/03-雪.txt": b"gamma", "other.txt": b"root"})
    root_rows = rows("folder", "other.txt")
    files = rows("01-Ω.txt", "02-π.txt", "03-雪.txt")
    open_archive("root", nested, root_rows)
    open_archive("nested", nested, files, suffix="\\folder\\")
    # Home selects the initially focused directory. Enter and Backspace
    # must change the guest's own list in the same process.
    open_archive("navigate", nested,
                 [*rows("folder"), *key(36), *key(13), *files, *key(8), *root_rows])

    payload = bytes(range(256)) * 129
    other = b"unrelated file\n"
    original = image({"01-Ω-check.txt": payload, "z.txt": other})
    edited = {"new-π.txt": payload, "z.txt": other}
    # Select the first entry and start an in-place rename with F2.
    start = [*rows("01-Ω-check.txt", "z.txt"), *key(36), *key(113), "focus text new-π.txt"]
    open_archive("cancel", original, [*start, "focus keydown 27", *rows("01-Ω-check.txt", "z.txt")])
    result = open_archive("rename", original, [*start, "focus keydown 13", *rows(*edited)],
                          updated=edited)
    # A new prefix and process must see the edited ZIP on disk.
    open_archive("reopen", result, rows(*edited))
