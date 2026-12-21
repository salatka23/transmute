"""Verify shell folders and item lists against a controlled prefix tree."""
from native_runner import verify


def prepare(root):
    prefix = root / "prefix"
    (prefix / "Library" / "Zeta").mkdir(parents=True)
    (prefix / "Library" / "Alpha.txt").write_bytes(b"alpha")
    (prefix / "Library" / "Beta.txt").write_bytes(b"beta")
    (prefix / "Users" / "Transmute" / "Desktop").mkdir(parents=True)
    return prefix


verify("shell_folder", b"ok", setup=prepare)
