"""Verify committed guest stream bytes separately from guest out parameters."""
from native_runner import verify

expected = bytes.fromhex("54 00 6f 99 fe 80 ff 22 c0 7f 00 5e 00 00 00 00 d3")
current = None


def setup(folder):
    global current
    current = folder
    prefix = folder / "prefix"
    (prefix / "work").mkdir(parents=True)
    (folder / "outside").mkdir()
    (prefix / "link").symlink_to(folder / "outside", target_is_directory=True)
    return prefix


def result(data):
    files = current / "prefix/work"
    if data != expected or (files / "δοκιμή-🚋.bin").read_bytes() != expected:
        raise SystemExit("stream contents on disk differ from independent expected bytes")
    if (files / "other.bin").read_bytes() != bytes.fromhex("99 fe 80"):
        raise SystemExit("create-always did not truncate the prior file")
    if list((current / "outside").iterdir()) or list(current.rglob("escape.bin")):
        raise SystemExit("a rejected stream path created a file")


verify("shell_stream", result, setup=setup, callbacks=30)
