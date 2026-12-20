"""Verify operation order, callback behavior and exact prefix effects."""
from native_runner import verify

source = bytes(range(251)) * 327
current = None


def setup(folder):
    global current
    current = folder
    prefix = folder / "prefix"
    work = prefix / "work"
    work.mkdir(parents=True)
    (prefix / "out").mkdir()
    (work / "input.bin").write_bytes(source)
    (work / "move.txt").write_bytes(b"move\r\n")
    (work / "old.txt").write_bytes(b"rename\n")
    (work / "obsolete.tmp").write_bytes(b"delete")
    return prefix


def result(data):
    prefix = current / "prefix"
    work = prefix / "work"
    out = prefix / "out"
    if data != "C:\\out\\δοκιμή-🚋.bin\0".encode("utf-16le"):
        raise SystemExit("newly created IShellItem did not identify the Unicode output")
    expected = {
        work / "input.bin": source,
        work / "rénommé.txt": b"rename\n",
        out / "δοκιμή-🚋.bin": source,
        out / "after.bin": source,
        out / "retired.bin": source,
        out / "moved.txt": b"move\r\n",
        out / "empty.bin": b"",
    }
    for path, content in expected.items():
        if path.read_bytes() != content:
            raise SystemExit(f"unexpected bytes in {path.name}")
    entries = {p for parent in (work, out) for p in parent.iterdir()}
    if entries != set(expected) | {out / "nested"} or not (out / "nested").is_dir():
        raise SystemExit("incorrect files left behind by a canceled, denied or unperformed action")
    if list(current.rglob("escape.bin")):
        raise SystemExit("an invalid relative name created a file")


verify("operations", result, setup=setup, callbacks=30)
