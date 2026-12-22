"""Offscreen Shell dialogs. No dialog writes files or consumes an implicit choice."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])


def action(number):
    return f"class=#32770 command {number}\n"


def choose(text):
    return f"class=Edit text {text}\n" + action(1)


first = "Résumé Ω.txt"
second = "two words.txt"
script = (
    choose("veto.txt") + choose(first) + choose(f'"{first}" "{second}"')
    + choose("Nested") + action(2) + choose(first) + action(7) + choose("new Ω")
    + choose(first) + action(6) + choose("..\\..\\none\\outside") + choose("link.txt")
    + choose(first) + choose(second)
)
expected_events = sum(len(line.removeprefix("class=Edit text ").encode("utf-16le")) // 2
                      if line.startswith("class=Edit text ") else 1 for line in script.splitlines())
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        work = Path(root)
        prefix = work / "drive"
        library = prefix / "Library"
        (library / "Nested").mkdir(parents=True)
        for file in ("veto.txt", first, second):
            (library / file).write_bytes(file.encode())
        outside = work / "outside.txt"
        outside.write_bytes(b"untouched")
        (library / "link.txt").symlink_to(outside)
        commands = work / "actions"
        commands.write_text(script, encoding="utf-8")
        start = time.monotonic()
        run = subprocess.run([runner, "--engine", engine, "--prefix", prefix,
                              "--events", commands, "--stats", fixture],
                             stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
        elapsed = (time.monotonic() - start) * 1000
        if run.returncode or run.stdout != b"open veto multi folder cancel save overwrite denied\n":
            raise SystemExit(f"shell_dialog {engine} status {run.returncode}, stdout={run.stdout!r} "
                             f"stderr={run.stderr[:128]!r} ... {run.stderr[-160:]!r}")
        stats = json.loads(run.stderr)
        if (stats["events"] != expected_events or stats["pending_events"] or stats["appkit_events"]
                or stats["exit_code"] or stats["fallback"] or stats["exceptions"] or stats["callbacks"] < 15
                or bool(stats["jit_instructions"]) != (engine == "jit")
                or bool(stats["interpreted"]) != (engine == "interp")):
            raise SystemExit(f"shell_dialog {engine} unexpected execution {stats}")
        if (outside.read_bytes() != b"untouched" or (library / "new Ω.txt").exists()
                or any((library / file).read_bytes() != file.encode() for file in ("veto.txt", first, second))):
            raise SystemExit("dialog altered host or guest file contents")
        print(f"shell_dialog {engine} {elapsed:.2f} ms, {stats['events']} offscreen events, "
              f"{stats['callbacks']} callbacks, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['interpreted']} interpreted, no fallback")
