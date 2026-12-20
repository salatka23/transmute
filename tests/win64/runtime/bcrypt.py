"""Compare guest bytes against standard independent hashlib and HMAC results."""
import hashlib
import hmac
import json
from pathlib import Path
import subprocess
import sys
import tempfile

runner, fixture, scratch = map(Path, sys.argv[1:])
known = b"".join(operation(data).digest()
                 for operation in (hashlib.sha256, lambda b: hmac.new(b"key", b, "sha256"), hashlib.sha512)
                 for data in (b"abc", b""))
for mode in ("jit", "interp"):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        p = subprocess.run([runner, "--engine", mode, "--stats", "--prefix", root, fixture],
                           capture_output=True, timeout=15)
        assert not p.returncode and p.stdout == known, p
        stats = json.loads(p.stderr)
        assert not stats["exit_code"] and not stats["fallback"], stats
        assert bool(stats["jit_instructions"]) == (mode == "jit"), stats
        print(f"{mode} CNG streaming, reusable and negative cases, {len(known)} known-answer bytes")
