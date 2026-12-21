"""Check the Win64 PE against binary answers without opening any native sockets."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


# In fixture order. The guest records actual WSA errors, independently of
# this table. It also checks each value against the calling thread's TEB.
ERRORS = (
    10047, 10044, 10041, 10043, 10022, 10022, 10022,    # creators
    10022, 10022, 10022, 10057, 10057, 10057, 10057,    # unbound / unconnected
    10038, 10014, 10014, 10014, 10014, 10014, 10047,    # bad handle, pointers, size, family
    10049, 10049, 10051, 10049, 10051, 10049,           # wildcard destination, other IPs, port zero
    10061, 10022, 10048, 10061,                         # no listener and duplicate bind
    10014, 10014, 10014, 10014, 10014, 10022, 10042, 10014,  # outputs and options
    10022, 10022, 10014, 10022, 10022, 10022, 10038,    # descriptor sets and timeout
    10038, 10093, 10093, 10038,                         # double close, shutdown, restart
)


def reference():
    def address(port):
        return struct.pack("<H", 2) + struct.pack(">HI8x", port, 0x7f000001)

    server, client = address(0x98ab), address(0x8123)
    request = bytes.fromhex("00 ff 61 80 62 00 01 02 03 04 05")
    reply = bytes.fromhex("09 08 07 00 06")
    stream = client + server + client + client + server + request[:7] + request + reply
    # Each 128-byte block starts one step further along the byte cycle.
    blocks = bytes((71 + block + 13 * (block * 128 + offset)) % 256
                   for block in range(545) for offset in range(128))
    return (
        ("malformed", struct.pack(f"<{len(ERRORS)}I", *ERRORS)),
        ("stream", stream),
        ("capacity", blocks[:69633]),
        ("threads", b"abcDEF!"),
        ("cleanup", struct.pack("<4I", *([10004] * 4))),
        ("exit", b"exit"),
        ("backlog", b"q"),
        ("isolated holder", b"A"),
        ("isolated peer", b"B"),
    )


def inspect(runner, fixture):
    result = subprocess.run([runner, "--inspect-imports", fixture], stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=5, check=True)
    metadata = json.loads(result.stdout)
    if metadata["machine"] != "amd64" or metadata["dll"]:
        raise SystemExit("Expected a Win64 x64 executable")
    imports = metadata["imports"]
    missing = [entry for entry in imports if entry["binding"] != "service"]
    if missing:
        raise SystemExit(f"Unresolved service imports {missing}")
    for dll in ("kernel32", "ws2_32"):
        symbols = Path(__file__).with_name(f"loopback_{dll}.def").read_text().split("EXPORTS")[1].split()
        actual = {entry["target"] for entry in imports if entry["library"] == dll + ".dll"}
        if actual != set(symbols):
            raise SystemExit(f"Unexpected {dll} import difference {actual ^ set(symbols)}")


def run_engine(runner, fixture, scratch, engine, cases):
    started = time.monotonic()
    services = instructions = 0

    def command(phase, prefix):
        return [runner, "--engine", engine, "--prefix", prefix, "--stats",
                "--arg", str(0x7a11beef), "--arg", str(phase), fixture]

    def check(phase, returncode, output, report):
        nonlocal services, instructions
        name, expected = cases[phase]
        label = f"loopback {engine} {name}"
        try:
            stats = json.loads(report)
        except (ValueError, UnicodeError):
            raise SystemExit(f"{label} exit={returncode} stderr={report[-600:]!r}") from None
        if returncode or stats["exit_code"] or stats["exceptions"] or stats["fallback"]:
            raise SystemExit(f"{label} failed at guest line {stats['exit_code']}, "
                             f"exceptions={stats['exceptions']}, fallback={stats['fallback']}")
        if (bool(stats["jit_instructions"]) != (engine == "jit") or
                bool(stats["interpreted"]) != (engine == "interp")):
            raise SystemExit(f"{label} unexpected execution mode")
        workers = {3: 6, 4: 4, 5: 4}.get(phase, 0)
        if stats["workers"] != workers:
            raise SystemExit(f"{label} joined {stats['workers']} guest workers, expected {workers}")
        if output != expected:
            index = next((i for i, (a, b) in enumerate(zip(output, expected)) if a != b),
                         min(len(output), len(expected)))
            field = f" error #{index // 4 + 1}" if phase == 0 else ""
            raise SystemExit(f"{label}{field} byte {index}, got {len(output)} bytes "
                             f"{output[index:index+16].hex()}, expected {len(expected)} "
                             f"{expected[index:index+16].hex()}")
        services += stats["services"]
        instructions += stats["jit_instructions"] + stats["interpreted"]

    def run(phase):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            proc = subprocess.run(command(phase, root), stdin=subprocess.DEVNULL,
                                  capture_output=True, timeout=12)
            check(phase, proc.returncode, proc.stdout, proc.stderr)

    for phase in range(7):
        run(phase)

    # Keep one listener alive throughout the other guest's failed connect,
    # independent bind to the same port, and successful local transfer.
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        with subprocess.Popen(command(7, root), stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as holder:
            try:
                deadline = time.monotonic() + 6
                while not (Path(root) / "ready").exists():
                    if holder.poll() is not None:
                        check(7, holder.returncode, *holder.communicate())
                        raise SystemExit("Isolation holder missed the ready signal")
                    if time.monotonic() >= deadline:
                        raise SystemExit("Isolation holder timed out before binding")
                    time.sleep(0.005)
                run(8)
                if holder.poll() is not None:
                    raise SystemExit("Isolation holder exited before its peer")
                (Path(root) / "release").touch()
                output, report = holder.communicate(timeout=6)
                check(7, holder.returncode, output, report)
            finally:
                if holder.poll() is None:
                    holder.kill()
                    holder.communicate()

    elapsed = (time.monotonic() - started) * 1000
    print(f"loopback {engine} {len(cases)} guest runs, {len(ERRORS)} error outcomes, "
          f"{sum(len(data) for _, data in cases)} exact output bytes, 14 workers, {services} services, "
          f"{instructions} instructions, no fallback, {elapsed:.2f} ms")


def main():
    before = time.monotonic()
    cases = reference()
    if sys.argv[1:] == ["--reference-only"]:
        elapsed = (time.monotonic() - before) * 1000
        print(f"Reference only, {len(cases)} cases, {len(ERRORS)} error outcomes, "
              f"{sum(len(data) for _, data in cases)} expected bytes in {elapsed:.2f} ms")
        return
    if len(sys.argv) != 4:
        raise SystemExit("verify.py RUNNER LOOPBACK.EXE SCRATCH | --reference-only")
    runner, fixture, scratch = map(Path, sys.argv[1:])
    inspect(runner, fixture)
    for engine in ("jit", "interp"):
        run_engine(runner, fixture, scratch, engine, cases)


if __name__ == "__main__":
    main()
