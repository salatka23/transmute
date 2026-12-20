"""Known Win64 socket results and byte streams. No native network access."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


# In the order of the guest's RECORD calls. The guest checks failure and
# thread-local last-error consistency without supplying these answers.
ERRORS = (
    10041, 10043, 10022, 10045, 10045,             # creation and stream operations
    10022, 10057, 10057, 10057, 10022, 10022, 10057,  # unbound or unconnected
    10039, 10039, 10014, 10014, 10049, 10049, 10047,  # destination
    10014, 10022, 10045, 10022, 10040, 10022,     # data, flags, size, no auto-bind
    10048, 10035, 10022, 10045, 10045, 10022,     # bind, empty, receive flags
    10014, 10014, 10014, 10014,                    # receive buffers and address
    10014, 10022, 10022, 10014, 10014, 10014,     # send descriptors and counters
    10045, 10045, 10045, 10014, 10040,             # async, partial, bad span, overflow
    10014, 10014, 10014, 10014, 10045, 10045,     # receive outputs and async
    10022, 10022, 10014,                           # receive descriptors
    10022, 10038, 10038, 10093, 10093, 10038,     # shutdown, close, cleanup, restart
)

KERNEL = set("""
    GetLastError GetModuleHandleW GetProcAddress GetStdHandle WriteFile
    CreateThread CreateEventW SetEvent WaitForSingleObject GetExitCodeThread
    CloseHandle ExitProcess VirtualAlloc VirtualProtect VirtualFree
""".split())


def reference():
    def address(port):
        return struct.pack("<H", 2) + struct.pack(">H4B8x", port, 127, 0, 0, 1)

    server, a, b = map(address, (0x9234, 0x8142, 0xace1))
    first = bytes.fromhex("00 ff 61 80 7a 00 01 02")
    packets = a + first[:3] + 2 * first + b"abc" + server + b"reply" + a + b"truntail"
    peers = b"firstotherdefault" + a + b + b"new" + a + b"ok" + b"rrebound"

    # Discontiguous receive buffers in a 12-byte block with holes. Truncating
    # the second packet overwrites just three bytes of the previous result.
    full = bytes.fromhex("61 55 55 62 63 80 21 55 ff 00 55 55")
    short = bytes.fromhex("63 55 55 62 63 80 21 55 61 62 55 55")
    vectors = a + full * 2 + short + full * 2 + b"bc\x80!1" + b"\xff\0a"
    # Within each 256-byte block the low byte runs through a full cycle.
    payload = bytes((157 + 29 * block + 17 * offset) % 256
                    for block in range(256) for offset in range(256))
    workers = a + b"abc" + a + b"defg!??!??" + struct.pack("<II", 10035, 10038)
    return (
        ("errors", struct.pack(f"<{len(ERRORS)}I", *ERRORS) + b"safe", 0),
        ("packets", packets, 0),
        ("peers", peers, 0),
        ("scatter and streams", vectors, 0),
        ("page edges", a + b"PAGEedge", 0),
        ("capacity", a + payload + b"!", 0),
        ("blocking", workers, 7),
        ("cleanup", struct.pack("<4I", *([10004] * 4)), 4),
        ("exit", b"exit", 4),
    )


def inspect(runner, fixture):
    proc = subprocess.run([runner, "--inspect-imports", fixture], stdin=subprocess.DEVNULL,
                          capture_output=True, check=True, timeout=5)
    info = json.loads(proc.stdout)
    if info["machine"] != "amd64" or info["dll"]:
        raise SystemExit("Expected a Win64 AMD64 executable")
    ws = Path(__file__).with_suffix(".def").read_text().split("EXPORTS")[1].split()
    expected = {("ws2_32.dll", symbol) for symbol in ws}
    expected.update(("kernel32.dll", symbol) for symbol in KERNEL)
    actual = {(imp["library"], imp["target"]) for imp in info["imports"]}
    if actual != expected:
        raise SystemExit(f"Unexpected import difference {sorted(actual ^ expected)}")
    missing = [imp for imp in info["imports"] if imp["binding"] != "service"]
    if missing:
        raise SystemExit(f"Missing guest services {missing}")


def check(engine, case, proc):
    name, expected, workers = case
    label = f"datagrams {engine} {name}"
    try:
        stats = json.loads(proc.stderr)
    except (ValueError, UnicodeError):
        raise SystemExit(f"{label} exit={proc.returncode} stderr={proc.stderr[-600:]!r}") from None
    if proc.returncode or stats["exit_code"] or stats["exceptions"] or stats["fallback"]:
        raise SystemExit(f"{label} failed at guest line {stats['exit_code']}, "
                         f"exceptions={stats['exceptions']}, fallback={stats['fallback']}")
    if (bool(stats["jit_instructions"]) != (engine == "jit") or
            bool(stats["interpreted"]) != (engine == "interp") or
            stats["workers"] != workers or not stats["services"]):
        raise SystemExit(f"{label} unexpected execution mode, workers or services {stats}")
    actual = proc.stdout
    if actual != expected:
        index = next((i for i, (x, y) in enumerate(zip(actual, expected)) if x != y),
                     min(len(actual), len(expected)))
        field = f" error #{1 + index // 4}" if name == "errors" and index < 4 * len(ERRORS) else ""
        raise SystemExit(f"{label}{field} byte {index}, got {len(actual)} bytes "
                         f"{actual[index:index+16].hex()}, expected {len(expected)} "
                         f"{expected[index:index+16].hex()}")
    return stats["services"], stats["jit_instructions"] + stats["interpreted"]


def main():
    before = time.monotonic()
    cases = reference()
    size = sum(len(data) for _, data, _ in cases)
    workers = sum(count for _, _, count in cases)
    summary = f"{len(cases)} cases, {len(ERRORS)} error outcomes, {size} exact bytes"
    if sys.argv[1:] == ["--reference-only"]:
        print(f"Reference only, {summary} in {(time.monotonic() - before)*1000:.2f} ms")
        return
    if len(sys.argv) != 4:
        raise SystemExit("datagrams.py RUNNER EXE SCRATCH | --reference-only")
    runner, fixture, scratch = (Path(arg).resolve() for arg in sys.argv[1:])
    inspect(runner, fixture)
    for engine in ("jit", "interp"):
        start = time.monotonic()
        services = instructions = 0
        for phase, case in enumerate(cases):
            with tempfile.TemporaryDirectory(dir=scratch) as root:
                command = [runner, "--engine", engine, "--prefix", root, "--stats",
                           "--arg", str(0x5a17da7a), "--arg", str(phase), fixture]
                proc = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, timeout=12)
                calls, steps = check(engine, case, proc)
                services += calls
                instructions += steps
        print(f"datagrams {engine} {summary}, {workers} workers, {services} services, "
              f"{instructions} instructions, no fallback, {(time.monotonic() - start)*1000:.2f} ms")


if __name__ == "__main__":
    main()
