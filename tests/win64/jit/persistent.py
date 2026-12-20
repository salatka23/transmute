"""Cold/warm in separate processes, corrupted cache, changed source, budget."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

runner, compute, smc, scratch = map(Path, sys.argv[1:])
with tempfile.TemporaryDirectory(dir=scratch, prefix="cache-") as tmp:
    root = Path(tmp)
    # Isolate host signing material with the binary, outside guest storage.
    binary = root / "transmute-win64"
    shutil.copy2(runner, binary)
    prefix = root / "guest"
    image = root / "compute.exe"
    code = compute.read_bytes()
    image.write_bytes(code)

    def launch(target, *params):
        before = time.perf_counter()
        run = subprocess.run([binary, "--cache", "--stats", "--prefix", prefix,
                              *params, target], capture_output=True, timeout=30)
        require = json.loads(run.stderr) if run.stderr.startswith(b"{") else None
        assert require and not require["fallback"] and not require["interpreted"], run
        print(target.name, "new", require["translations"], "restored", require["persistent_hits"],
              "rejected", require["cache_rejected"], f"wall_ms={(time.perf_counter()-before)*1000:.2f}")
        return run, require

    def check(constant):
        run, stats = launch(image, "--arg", "7", "--arg", "42")
        x = 7 * 37 + 42
        expected = (((x >> 7) ^ (x << 11) ^ constant) + 3) & 0xFFFFFFFF
        assert stats["exit_code"] == expected and run.returncode == expected & 255, stats
        return stats

    initial = check(0x5A12B37D)
    assert initial["translations"] == 1 and not initial["persistent_hits"]
    warm = check(0x5A12B37D)
    assert warm["persistent_hits"] == 1 and not warm["translations"] and warm["cpu"] == initial["cpu"]
    assert warm["jit_instructions"] and warm["jit_blocks"]
    limited = subprocess.run([binary, "--cache", "--prefix", prefix, "--limit", "3", image],
                             capture_output=True, timeout=10)
    assert limited.returncode == 125 and b"instruction limit" in limited.stderr, limited
    path = prefix / ".transmute" / "blocks-v1"
    original = path.read_bytes()
    assert len(original) > 80 and path.stat().st_mode & 0o077 == 0
    for damaged in (original[:-1], original[:75] + bytes([original[75]^1]) + original[76:],
                    original + b"bad", b"bad"):
        path.write_bytes(damaged)
        result = check(0x5A12B37D)
        assert not result["persistent_hits"] and result["cache_rejected"] == 1, result
    key = root / ".transmute" / "jit-key-v1"
    assert key.stat().st_mode & 0o077 == 0 and not (prefix / ".transmute/jit-key-v1").exists()
    key.chmod(0o644)
    failed = subprocess.run([binary, "--cache", "--prefix", prefix, image], capture_output=True, timeout=10)
    assert failed.returncode == 125 and b"insecure installation" in failed.stderr, failed
    key.chmod(0o600)
    key.unlink()
    assert check(0x5A12B37D)["cache_rejected"] == 1
    marker = (0x5A12B37D).to_bytes(4,"little")
    assert code.count(marker) == 1
    # Change immediate bytes without moving any instructions.
    image.write_bytes(code.replace(marker,(0x5A12B376).to_bytes(4,"little")))
    different = check(0x5A12B376)
    assert different["translations"] == 1 and not different["persistent_hits"]
    assert check(0x5A12B376)["persistent_hits"] == 1
    for i in range(2):
        run, stats = launch(smc)
        assert run.returncode == 0 and run.stdout == (Path(__file__).parents[2] /
            "fx/corpus/expected/jit_smc.txt").read_text(encoding="utf-8").replace("\n", "\r\n").encode()
        assert stats["invalidations"] >= 2000, stats
        if i:
            assert stats["persistent_hits"] > 0, stats
