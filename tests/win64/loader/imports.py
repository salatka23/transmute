"""Cross-check import classification without ever starting a guest process."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

runner, directory, readobj, scratch = map(Path, sys.argv[1:])
with tempfile.TemporaryDirectory(dir=scratch) as root:
    prefix = Path(root) / "unused"

    def inspect(name):
        image = directory / name
        run = subprocess.run([runner, "--prefix", prefix, "--inspect-imports", image],
                             check=True, capture_output=True, timeout=5)
        assert not prefix.exists() and not run.stderr, run
        data = json.loads(run.stdout)
        assert data["machine"] == "amd64" and data["dll"] == name.endswith(".dll")
        # LLVM reads the same unmodified COFF bytes independently.
        output = subprocess.check_output([readobj, "--coff-imports", image], text=True)
        reference = []
        for line in output.splitlines():
            if line in {"Import {", "DelayImport {"}:
                delayed = line.startswith("Delay")
            elif line.startswith("  Name: "):
                library = line.split(": ", 1)[1]
            elif match := re.fullmatch(r"\s+Symbol: (.*) \((\d+)\)", line):
                reference.append((library, match[1] or "#" + match[2], delayed))
        entries = data["imports"]
        assert sorted((e["dll"], e["symbol"], e["delayed"]) for e in entries) == sorted(reference), (entries, reference)
        assert len({e["iat_rva"] for e in entries}) == len(entries)
        return {(e["library"], e["target"]): e for e in entries}

    assert not inspect("compute.exe") and not inspect("math64.dll")
    bad = inspect("system_exports.exe")
    assert bad["user32.dll", "GetTickCount"]["binding"] == "missing"
    assert bad["kernel32.dll", "GetProcAddress"]["binding"] == "service"
    assert sum(e["binding"] == "missing" for e in bad.values()) == 1
    assert inspect("crt_cmdline.exe")["msvcrt.dll", "_acmdln"]["binding"] == "data"
    assert inspect("modules.exe")["math64.dll", "combine"]["binding"] == "external"
    assert inspect("subclass.exe")["comctl32.dll", "SetWindowSubclass"]["symbol"] == "#410"
    delay = inspect("delay.exe")
    assert {e["target"] for e in delay.values() if e["delayed"]} == {"observe", "optional_feature"}
    assert all(e["binding"] == "external" for e in delay.values() if e["delayed"])
    # Nothing can confuse an invalid PE with a program with no dependencies.
    malformed = Path(root) / "not-pe.exe"
    malformed.write_bytes(b"MZ")
    run = subprocess.run([runner, "--inspect-imports", malformed], capture_output=True, timeout=5)
    assert run.returncode == 125 and not run.stdout and run.stderr
    script = Path(__file__).parents[3] / "scripts/win64/import-coverage.py"
    paths = [directory / n for n in ("system_exports.exe", "modules.exe", "system_exports.exe", "delay.exe")]
    report = json.loads(subprocess.check_output([sys.executable, "-B", script, runner, "--json", *paths]))
    assert len(report["files"]) == 3 and report["files"][2]["delayed"] == 2, report
    assert report["missing"] == [{"name": "user32.dll!GetTickCount", "files": [0]}], report
    assert {d["name"] for d in report["external"]} == {"delay_optional.dll", "late64.dll", "math64.dll"}
    print("Validated names, ordinals, IAT slots, delayed loads and DLL ownership against llvm-readobj.")
