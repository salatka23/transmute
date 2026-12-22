"""Run an FX corpus PE in both native Darwin engines against its checked-in answers.

--installed runs a copy inside the prefix, for programs that start themselves.
"""

from difflib import unified_diff
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

installed = "--installed" in sys.argv
runner, fixture, expected, scratch = map(Path, (a for a in sys.argv[1:] if a != "--installed"))
case = expected.stem
answer = expected.read_text()
for mode in ("interp", "jit"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        program = fixture
        if installed:
            program = Path(root) / fixture.name
            shutil.copyfile(fixture, program)
        # A prefix that the runner creates has the folders of Windows.
        prefix = Path(root) / "new" if case == "registry_tools" else root
        start = time.perf_counter()
        run = subprocess.run([runner, "--engine", mode, "--stats", "--prefix", prefix,
                              "--limit", "500000000", program],
                             # Other tests must not count towards this one's limit.
                             start_new_session=case == "process_limit",
                             capture_output=True, timeout=180)
        ms = 1000 * (time.perf_counter() - start)
        output = run.stdout.decode().replace("\r\n", "\n")
        if run.returncode or output != answer:
            print("".join(unified_diff(answer.splitlines(True), output.splitlines(True),
                                       str(expected), mode)), file=sys.stderr)
            raise SystemExit(f"{mode}: exit={run.returncode}, {run.stderr.decode()}")
        stats = json.loads(run.stderr.splitlines()[-1]) # after any messages
        assert stats["services"] > 0
        if mode == "jit":
            assert stats["jit_instructions"] and not stats["fallback"]
        else:
            assert stats["interpreted"] and not stats["jit_instructions"]
        if case == "apc":
            assert stats["callbacks"] == 7 and stats["workers"] == 1
        if case == "win32_callbacks":
            assert stats["workers"] >= 24 and stats["callbacks"] >= 3
        if case in ("dll_user", "dynload"):
            assert stats["dll_attaches"] and stats["dll_detaches"]
        if case == "file_io":
            assert not (Path(root) / "fx_io_dir").exists()
        print(f"{case} {mode} {ms:.2f} ms, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT ops, {stats['fallback']} fallback")
