"""Verify guest-only folder picker callbacks, PIDL ownership and root checks."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])
accept = "class=#32770 command 1\n"
cancel = "class=#32770 command 2\n"
edits = [r"C:\Other", "Link", "file.txt", "Two"]
script = accept * 2 + cancel + "".join(f"class=Edit text {name}\n{accept}" for name in edits)
expected_events = 7 + sum(map(len, edits))
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        work = Path(root)
        prefix = work / "drive"
        library = prefix / "Library"
        (library / "Δοκιμή").mkdir(parents=True)
        (library / "Two").mkdir()
        (library / "file.txt").write_bytes(b"ordinary file")
        (prefix / "Other").mkdir()
        (work / "outside").mkdir()
        (library / "Link").symlink_to(work / "outside", target_is_directory=True)
        commands = work / "actions"
        commands.write_text(script, encoding="utf-8")
        start = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", prefix,
                              "--events", commands, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
        elapsed = (time.monotonic() - start) * 1000
        if run.returncode or run.stdout != "C:\\Library\\Δοκιμή\0".encode("utf-16le"):
            raise SystemExit(f"shell_browse {engine} status {run.returncode}, stdout={run.stdout!r} "
                             f"stderr={run.stderr[:128]!r} ... {run.stderr[-160:]!r}")
        stats = json.loads(run.stderr)
        if (stats["events"] != expected_events or stats["pending_events"] or stats["appkit_events"]
                or stats["exit_code"] or stats["fallback"] or stats["exceptions"] or stats["callbacks"] < 4
                or bool(stats["jit_instructions"]) != (engine == "jit")
                or bool(stats["interpreted"]) != (engine == "interp")):
            raise SystemExit(f"shell_browse {engine} unexpected execution {stats}")
        print(f"shell_browse {engine} {elapsed:.2f} ms, {stats['events']} offscreen events, "
              f"{stats['callbacks']} callbacks, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
