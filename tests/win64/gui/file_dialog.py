"""Win64 open/save behavior against a separate, disposable guest drive."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

runner, fixture, scratch = map(Path, sys.argv[1:])


def select(path, button=1):
    return f"class=Edit text {path}\nclass=#32770 command {button}\n"


def choose(button):
    return f"class=#32770 command {button}\n"


source = "input🧪.data"
existing = select("existing.txt")
script = (
    select(source) + select("not committed", 2) + "class=#32770 close\n" + choose(1)
    + "".join(select(value) for value in ("absent.txt", r"missing\name", r"C:\Docs Ω",
                                         r"..\..\escape.txt", "link.txt", r"\\server\share\x"))
    + select(source)*5 + select("C:\\Docs Ω\\" + source) + choose(1)
    + select('"space name.txt" "input🧪.data"')
    + select("new Ω") + select("new Ω.txt") + select("as.bin")
    + existing + choose(7) + choose(2)
    + existing + choose(7) + select("fresh.txt")
    + existing + choose(6)
    + select("maybe.txt") + choose(6)
    + select("page") + existing  # No explicit confirmation for this final overwrite.
)
# Each file dialog owns Edit, OK and Cancel. Each explicit confirmation
# has a file label, Yes and No. A missing reply creates no extra dialog.
expected_events = expected_windows = 0
for line in script.splitlines():
    if line.startswith("class=Edit text "):
        expected_events += len(line.removeprefix("class=Edit text ").encode("utf-16-le")) // 2
    else:
        expected_events += 1
        expected_windows += 4
for actions, expected in (
    ("", b"GUI file dialog requires selection OK\n"),
    ("main command 1\n", None),
    ("class=Edit text abandoned\n", None),
    (script, b"GUI guest file dialogs OK\n"),
):
    states = []
    for engine in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            work = Path(root).resolve()
            home, prefix = work / "home", work / "drive"
            home.mkdir()
            env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), TMPDIR=str(home))
            docs = prefix / "Docs Ω"
            docs.mkdir(parents=True)
            (work / "escape.txt").write_bytes(b"untouched")
            (docs / "link.txt").symlink_to(work / "escape.txt")
            (docs / "existing.txt").write_bytes(b"existing")
            (docs / source).write_bytes(b"SEED")
            (docs / "space name.txt").touch()
            cmd = [runner, "--engine", engine, "--prefix", prefix, "--stats"]
            if actions:
                events = work / "commands"
                events.write_text(actions, encoding="utf-8")
                cmd += ["--events", events]
            start = time.perf_counter()
            result = subprocess.run([*cmd, fixture], capture_output=True, timeout=15, env=env)
            ms = (time.perf_counter()-start)*1000
            stats = json.loads(result.stderr.splitlines()[0])
            assert not stats["fallback"] and not stats["exceptions"], stats
            assert stats["workers"] == 1 and not stats["appkit_events"], stats
            assert (stats["jit_instructions"] > 0) == (engine == "jit"), stats
            assert (stats["interpreted"] > 0) == (engine == "interp"), stats
            if expected is None:
                assert result.returncode == 125 and b"unconsumed" in result.stderr, result
                assert stats["pending_events"] == stats["events"] > 0, stats
            else:
                assert result.returncode == 0 and result.stdout == expected, result
                assert not stats["pending_events"] and stats["exit_code"] == 0, stats
            files = {source, "existing.txt", "link.txt", "space name.txt"}
            if actions == script:
                assert stats["events"] == expected_events and stats["windows"] == expected_windows, stats
                assert (docs / "new Ω.txt").read_bytes() == b"guest"
                files.add("new Ω.txt")
            else:
                assert not stats["windows"], stats
            assert {p.name for p in docs.iterdir()} == files
            assert (docs / "existing.txt").read_bytes() == b"existing"
            assert (docs / source).read_bytes() == b"SEED"
            assert (work / "escape.txt").read_bytes() == b"untouched"
            states.append(stats["cpu"])
            print(f"{engine} {stats['windows']} windows, {stats['events']} events, "
                  f"{stats['messages']} messages, {stats['jit_instructions']} JIT / "
                  f"{stats['interpreted']} interpreted, {ms:.2f} ms")
    assert states[0] == states[1], states
