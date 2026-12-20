"""Check the pinned unmodified x64 7-Zip Extra executable on an owned archive."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import zipfile


def digest(data):
    return hashlib.sha256(data).hexdigest()


files = {
    "hello.txt": b"Transmute on Apple Silicon\r\n" * 100,
    "docs and data/資料-π.bin": bytes(range(256)) * 16,
    "empty": b"",
}
expected = {path: digest(data) for path, data in files.items()}
runner, exe, scratch = map(Path, sys.argv[1:])
assert digest(exe.read_bytes()) == "dd3757f31c97e33776f2590317d4fb12f2da075db3dbb1e3f94d0f2a01d84ffa"
for engine in ("jit", "interp"):
    with tempfile.TemporaryDirectory(prefix="7zip-", dir=scratch) as root:
        archive = Path(root) / "owned.zip"
        with zipfile.ZipFile(archive, "w") as z:
            for path, data in files.items():
                z.writestr(zipfile.ZipInfo(path, (2025, 6, 8, 9, 10, 12)), data, zipfile.ZIP_DEFLATED)
        start = time.perf_counter()
        run = subprocess.run(
            [runner, "--engine", engine, "--prefix", root, "--stats", exe, "x", "-y",
             "-oextracted", "owned.zip"], stdin=subprocess.DEVNULL, capture_output=True, timeout=90,
        )
        elapsed = time.perf_counter() - start
        assert run.returncode == 0 and b"Everything is Ok" in run.stdout, run
        stats = json.loads(run.stderr)
        assert not stats["exit_code"] and stats["host"] == "arm64", stats
        if engine == "jit":
            assert stats["jit_instructions"] and not stats["fallback"] and not stats["interpreted"], stats
        else:
            assert stats["interpreted"] and not stats["jit_instructions"], stats
        out = Path(root) / "extracted"
        got = {p.relative_to(out).as_posix(): digest(p.read_bytes()) for p in out.rglob("*") if p.is_file()}
        assert got == expected, (got, expected)
        print(f"7za.exe 26.06 {engine} seconds={elapsed:.3f} jit={stats['jit_instructions']} "
              f"interp={stats['interpreted']} fallback={stats['fallback']} SHA-256={got}")

        # Reverse the direction. 7za builds a fresh ZIP with Deflate and
        # Python independently checks all entry names, checksums and bytes.
        create = subprocess.run(
            [runner, "--engine", engine, "--prefix", root, "--stats", exe, "a", "-tzip",
             "-mx=1", "-mmt=1", "roundtrip.zip", "extracted"],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=90,
        )
        assert not create.returncode and b"Everything is Ok" in create.stdout, create
        writer = json.loads(create.stderr)
        assert not writer["exit_code"] and not writer["fallback"], writer
        assert bool(writer["jit_instructions"]) == (engine == "jit"), writer
        with zipfile.ZipFile(Path(root) / "roundtrip.zip") as z:
            assert z.testzip() is None
            archived = {entry.filename: digest(z.read(entry)) for entry in z.infolist() if not entry.is_dir()}
            assert archived == {"extracted/" + name: value for name, value in expected.items()}, archived
        print(f"7za.exe ZIP writer {engine} jit={writer['jit_instructions']} "
              f"interp={writer['interpreted']} fallback={writer['fallback']}")

        # Two or more entries exercise the compressed 7z header, including
        # OLE Automation's deep copy of a string-valued compression property.
        pack = subprocess.run(
            [runner, "--engine", engine, "--prefix", root, "--stats", exe, "a", "-t7z",
             "-mmt=1", "-mx=1", "packed.7z", "extracted"],
            stdin=subprocess.DEVNULL, capture_output=True, timeout=90,
        )
        assert pack.returncode == 0 and b"Everything is Ok" in pack.stdout, pack
        stats = json.loads(pack.stderr)
        assert not stats["exit_code"] and not stats["fallback"], stats
        assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
        for path, data in files.items():
            body = subprocess.check_output(["/usr/bin/tar", "-xOf", Path(root) / "packed.7z",
                                            "extracted/" + path], timeout=15)
            assert body == data, path
        print(f"7za.exe 7z writer {engine} jit={stats['jit_instructions']} "
              f"interp={stats['interpreted']} fallback={stats['fallback']}")

        if engine == "jit":
            check = [runner, "--engine", "jit", "--cache", "--stats", "--prefix", root, exe, "t", "owned.zip"]
            launches = [subprocess.run(check, capture_output=True, timeout=60) for _ in range(2)]
            for p in launches:
                assert p.returncode == 0 and b"Everything is Ok" in p.stdout, p
            cold, warm = (json.loads(p.stderr) for p in launches)
            assert not cold["persistent_hits"] and warm["persistent_hits"] > 1000, (cold, warm)
            assert not warm["cache_rejected"] and not warm["fallback"] and not warm["interpreted"], warm
            assert warm["translations"] < cold["translations"] // 10, (cold, warm)
            print(f"7za.exe cache restored={warm['persistent_hits']} "
                  f"new translations={cold['translations']}->{warm['translations']}")
