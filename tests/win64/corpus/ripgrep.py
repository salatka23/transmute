"""Verify unmodified Windows x64 ripgrep on an independently generated UTF-8 corpus."""
import argparse
import hashlib
import json
from pathlib import Path, PureWindowsPath
import re
import subprocess
import tempfile
import time

root = Path(__file__).resolve().parents[3]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("runner", type=Path)
parser.add_argument("--engine", choices=("jit", "interp"), default="jit")
parser.add_argument("--exe", type=Path, default=root / "artifacts/win64/ripgrep/rg.exe")
args = parser.parse_args()
runner = args.runner.resolve(strict=True)
exe = args.exe.absolute()
if not exe.is_file():
    print("Windows ripgrep missing. Run scripts/win64/fetch-ripgrep.sh first.")
    raise SystemExit(77)
digest = "a140ac0ec5346e6aa59e13bdb09f001237632bafcede54c13b885e08efcecf64"
assert hashlib.sha256(exe.read_bytes()).hexdigest() == digest, exe


def execute(command, code=0):
    before = time.monotonic()
    run = subprocess.run([runner, "--engine", args.engine, "--limit", "500000000", "--prefix", drive,
                          "--stats", exe, *command], cwd=host, env=env, capture_output=True,
                         stdin=subprocess.DEVNULL, timeout=100)
    ms = 1000 * (time.monotonic() - before)
    if run.returncode != code:
        raise AssertionError((command, run.returncode, run.stdout[:400], run.stderr[-512:]))
    stats = json.loads(run.stderr)
    assert stats["exit_code"] == code and stats["host"] == "arm64", stats
    assert stats["fallback"] == stats["exceptions"] == 0, stats
    assert bool(stats["jit_instructions"]) == (args.engine == "jit"), stats
    assert bool(stats["interpreted"]) == (args.engine == "interp"), stats
    print(f"ripgrep {command[0]} {args.engine} returned {code} in {ms:.2f} ms with "
          f"{stats['jit_instructions']} translated, {stats['interpreted']} interpreted, "
          f"{stats['workers']} workers and zero fallback")
    return run.stdout, stats


with tempfile.TemporaryDirectory(prefix="ripgrep-", dir=runner.parent) as temp:
    host = Path(temp)
    drive = host / "drive"
    directory = drive / "search"
    for p in (host / "home", host / "tmp", drive / "Temp", drive / "Windows/System32", directory):
        p.mkdir(parents=True)
    env = {"HOME": str(host / "home"), "CFFIXED_USER_HOME": str(host / "home"),
           "TMPDIR": str(host / "tmp"), "LC_ALL": "C"}
    version, _ = execute(["--version"])
    assert version.splitlines()[0].split()[:2] == [b"ripgrep", b"16.0.0"], version

    pattern = rb"needle-[0-9]{3}"
    expected = []
    for i in range(24):
        path = directory / f"資料 Ω {i % 6}" / f"notes π-{i:02}.txt"
        path.parent.mkdir(exist_ok=True)
        path.write_bytes((f"preamble {i}\nnaïve needle-{i:03d} • needle-{800+i:03d}\n"
                          f"needle-XX{i % 10}\nneedle-{99+i:03d}\n").encode())
        offset = 0
        for line_num, line in enumerate(path.read_bytes().splitlines(keepends=True), 1):
            for hit in re.finditer(pattern, line):
                expected.append((path.relative_to(drive).as_posix(), line_num, offset, line,
                                 hit.start(), hit.end(), hit.group()))
            offset += len(line)
    (directory / "empty.txt").touch()
    (directory / "nonmatch.txt").write_bytes(b"needle-xx1\n")
    (directory / "ignored.txt").write_bytes(b"needle-789\n")
    (directory / "skip.log").write_bytes(b"needle-987\n")
    (directory / ".ignore").write_bytes(b"ignored.txt\n")
    assert len(expected) == 72
    raw, stats = execute(["--json", "--no-config", "--threads", "4", "--glob", "!*.log",
                          pattern.decode(), r"C:\search"])
    assert stats["workers"] >= 2, stats
    found = []
    records = [json.loads(line) for line in raw.splitlines()]
    for record in records:
        if record["type"] != "match":
            continue
        data = record["data"]
        path = PureWindowsPath(data["path"]["text"]).relative_to("C:\\").as_posix()
        for hit in data["submatches"]:
            found.append((path, data["line_number"], data["absolute_offset"], data["lines"]["text"].encode(),
                          hit["start"], hit["end"], hit["match"]["text"].encode()))
    assert sorted(found) == sorted(expected), (len(found), found[:4], expected[:4])
    assert records[-1]["type"] == "summary" and records[-1]["data"]["stats"]["matches"] == 72, records[-1]
    print(f"verified {len(found)} matches, paths, lines and byte spans across 24 files")
    # A positive --glob explicitly includes even an otherwise ignored
    # matching file. -j1 exercises the other traversal implementation.
    totals, _ = execute(["--count-matches", "--no-config", "--color", "never", "--with-filename",
                         "--threads", "1", "--glob", "*.txt", pattern.decode(), r"C:\search"])
    counts = {}
    for line in totals.decode().splitlines():
        filename, n = line.rsplit(":", 1)
        key = PureWindowsPath(filename).relative_to("C:\\").as_posix()
        assert key not in counts, line
        counts[key] = int(n)
    assert counts == {**{item[0]: 3 for item in expected}, "search/ignored.txt": 1}, counts
    print("verified 73 matches with explicit positive glob overriding .ignore")
    quiet, _ = execute(["--quiet", "--no-config", "unmatched-Ω", r"C:\search\nonmatch.txt"], 1)
    assert not quiet, quiet
    # Search a single mapped file with a capture split across a 16 KiB
    # page boundary. Compare the streaming path independently as well.
    mapped = directory / "single Ω.bin"
    prefix = b"x\n" * 8190
    mapped.write_bytes(prefix + b"needle-908\nunmatched\nneedle-205\n" + b"-\n" * 32768)
    for access in ("--mmap", "--no-mmap"):
        lines, _ = execute([access, "--no-config", "--color", "never", "--line-number",
                            "--replace", "value=$1", r"needle-(\d{3})", r"C:\search\single Ω.bin"])
        assert lines.splitlines() == [b"8191:value=908", b"8193:value=205"], lines[:120]
    print("verified mapped and streamed search, captures and line numbers across page boundaries")
