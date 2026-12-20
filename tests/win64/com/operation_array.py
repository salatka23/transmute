"""Verify independent array copies, enumeration, rollback and renaming."""
from native_runner import verify

source = {"alpha.bin": bytes(range(250)) * 29, "β.txt": "δοκιμή 🌲\r\n".encode()}
prefix = None


def setup(folder):
    global prefix
    prefix = folder / "prefix"
    for sub in ("out", "work", "moved"):
        (prefix / sub).mkdir(parents=True)
    for name, data in source.items():
        (prefix / "work" / name).write_bytes(data)
    (prefix / "work" / "alone.dat").write_bytes(b"renamed")
    return prefix


def result(data):
    expected = {"work/renamed.dat": b"renamed", "out/marker": b""}
    for name, content in source.items():
        stem, extension = name.split(".")
        expected["out/" + name] = content
        expected[f"out/{stem} (2).{extension}"] = content
    actual = {str(f.relative_to(prefix)): f.read_bytes() for sub in ("out", "work", "moved")
              for f in (prefix / sub).iterdir()}
    if data or expected != actual:
        raise SystemExit(f"shell item array transfer mismatch: {sorted(actual)}")


verify("operation_array", result, setup=setup, callbacks=30)
