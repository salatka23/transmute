"""Verify virtual USER32 records against fixed Win64 byte offsets on both engines."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


ADAPTER = r"\\.\DISPLAY1"
INTERFACE = r"\\?\DISPLAY#TMT0001#0000#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"
NATIVE = (1920, 1080)
SAVED = (1024, 768)
MODES = (NATIVE, (1600, 900), (1366, 768), (1280, 1024),
         (1280, 720), SAVED, (800, 600), (640, 480))


def field(text, count, wide):
    encoding = "utf-16-le" if wide else "ascii"
    if len(text) >= count:
        raise ValueError(f"{text!r} has no room for a terminator")
    return text.ljust(count, "\0").encode(encoding)


def device(wide, kind):
    if kind == "adapter":
        name, label, flags, identity = ADAPTER, "Transmute Metal", 5, r"ROOT\TRANSMUTE_DISPLAY\0000"
    else:
        name, label, flags = ADAPTER + r"\Monitor0", "Transmute Virtual Monitor", 3
        identity = INTERFACE if kind == "interface" else r"MONITOR\TMT0001\0000"
    return (struct.pack("<I", 840 if wide else 424) + field(name, 32, wide) +
            field(label, 128, wide) + struct.pack("<I", flags) +
            field(identity, 128, wide) + field("", 128, wide))


def mode(wide, dimensions, legacy=False):
    record = bytearray(220 if wide else 156)
    name = field(ADAPTER, 32, wide)
    record[:len(name)] = name
    size = len(record)
    if legacy:
        size = 212 if wide else 124
        struct.pack_into("<I", record, size, 0xcafef00d)
    # DEVMODE public header and the five DWORDs at dmBitsPerPel. Unused
    # printer fields, origin, orientation, scaling and panning are all zero.
    struct.pack_into("<4HI", record, 64 if wide else 32, 0x401, 0x401, size, 0, 0x207c00a0)
    struct.pack_into("<5I", record, 168 if wide else 104, 32, *dimensions, 0, 60)
    return bytes(record)


def monitor(wide, dimensions):
    width, height = dimensions
    return (struct.pack("<10I", 104 if wide else 72, 0, 0, width, height,
                        0, 0, width, height - 40, 1) + field(ADAPTER, 32, wide))


def snapshot(label, active, saved):
    yield label + " current A", mode(False, active)
    yield label + " registry W", mode(True, saved)
    yield label + " monitor A", monitor(False, active)
    yield label + " monitor W", monitor(True, active)


def records(phase):
    if phase == 0:
        for kind in ("adapter", "monitor", "interface"):
            for wide in (False, True):
                yield f"{kind} {'W' if wide else 'A'}", device(wide, kind)
        for index, resolution in enumerate(MODES):
            yield f"mode {index} A", mode(False, resolution)
            yield f"mode {index} W", mode(True, resolution)
        yield "legacy A", mode(False, NATIVE, True)
        yield "legacy W", mode(True, NATIVE, True)
        # The handle field is normalized to present or absent by the PE.
        for label, flags, handle, x, y in (("edge", 1, 1, 1919, 0), ("hidden", 0, 1, 10, 59),
                                           ("visible", 1, 1, 25, 27), ("none", 0, 0, 0, 0)):
            yield "cursor " + label, struct.pack("<IIQii", 24, flags, handle, x, y)
        yield from snapshot("test", NATIVE, NATIVE)
        yield from snapshot("fullscreen", (1280, 720), NATIVE)
        yield from snapshot("deferred", (1280, 720), (800, 600))
        yield from snapshot("apply", (800, 600), (800, 600))
        yield from snapshot("save", SAVED, SAVED)
        yield from snapshot("temporary", NATIVE, SAVED)
    elif phase in (1, 2):
        baseline = SAVED if phase == 1 else NATIVE
        yield from snapshot("open", baseline, baseline)
        yield "new process cursor", struct.pack("<IIQii", 24, 0, 0, 0, 0)
        yield from snapshot("temporary", (640, 480), baseline)
        yield from snapshot("restore", baseline, baseline)
    elif phase == 3:
        yield "failed save", mode(True, NATIVE)


def check_bytes(actual, expected):
    offset = 0
    for label, record in expected:
        got = actual[offset:offset + len(record)]
        if got != record:
            i = next((i for i, (x, y) in enumerate(zip(got, record)) if x != y), len(got))
            raise ValueError(f"{label} at byte {i}, stream offset {offset+i}: "
                             f"got {got[i:i+8].hex()}, expected {record[i:i+8].hex()}")
        offset += len(record)
    if len(actual) != offset:
        raise ValueError(f"unexpected {len(actual) - offset} trailing bytes")


def inspect(runner, exe, env):
    result = subprocess.run([runner, "--inspect-imports", exe], capture_output=True, check=True,
                            timeout=5, stdin=subprocess.DEVNULL, env=env)
    info = json.loads(result.stdout)
    symbols = Path(__file__).with_suffix(".def").read_text().split("EXPORTS")[1].split()
    required = {("user32.dll", symbol) for symbol in symbols}
    required.update({("gdi32.dll", "GetDeviceCaps"), ("kernel32.dll", "WriteFile")})
    bound = {(item["library"], item["target"]) for item in info["imports"]}
    if info["machine"] != "amd64" or info["dll"] or required - bound:
        raise SystemExit(f"expected an AMD64 PE with display imports, missing {sorted(required - bound)}")
    if any(item["binding"] != "service" for item in info["imports"]):
        raise SystemExit("display fixture has an unbound or external import")


def verify(engine, phase, proc, expected):
    try:
        stats = json.loads(proc.stderr)
    except ValueError:
        raise SystemExit(f"{engine} phase {phase} exit={proc.returncode} stderr={proc.stderr[-700:]!r}") from None
    if proc.returncode or stats["exit_code"] != 0:
        raise SystemExit(f"{engine} phase {phase} failed at guest line {stats['exit_code']} "
                         f"after {len(proc.stdout)} bytes")
    if (stats["host"] != "arm64" or stats["fallback"] or stats["exceptions"] or
            stats["events"] or stats["pending_events"] or stats["appkit_events"] or
            stats["windows"] != (2 if phase == 0 else 0) or not stats["services"] or
            bool(stats["jit_instructions"]) != (engine == "jit") or
            bool(stats["interpreted"]) != (engine == "interp")):
        raise SystemExit(f"{engine} phase {phase} unexpected execution statistics {stats}")
    try:
        check_bytes(proc.stdout, expected)
    except ValueError as exc:
        raise SystemExit(f"{engine} phase {phase} {exc}") from None
    return stats["services"], stats["jit_instructions"] + stats["interpreted"]


def main():
    start = time.perf_counter()
    vectors = [list(records(phase)) for phase in range(4)]
    sizes = [sum(len(record) for _, record in group) for group in vectors]
    if sizes != [10584, 1680, 1680, 220]:
        raise SystemExit(f"unexpected reference sizes {sizes}")
    print(f"Display reference, {sum(map(len, vectors))} records, {sum(sizes)} bytes, "
          f"{1000 * (time.perf_counter() - start):.2f} ms")
    if sys.argv[1:] == ["--reference-only"]:
        return
    if len(sys.argv) != 4:
        raise SystemExit("display.py RUNNER EXE SCRATCH | --reference-only")
    runner, exe, scratch = (Path(arg).resolve() for arg in sys.argv[1:])
    for engine in ("interp", "jit"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            home = Path(root) / "home"
            home.mkdir()
            env = dict(os.environ, HOME=str(home), CFFIXED_USER_HOME=str(home), TMPDIR=str(home))
            if engine == "interp":
                inspect(runner, exe, env)
            for phase, expected in enumerate(vectors):
                prefix = Path(root) / ("saved" if phase < 2 else "fresh" if phase == 2 else "invalid")
                prefix.mkdir(exist_ok=True)
                state = prefix / ".transmute" / "display-v1"
                if phase == 3:
                    state.parent.mkdir()
                    state.write_bytes(struct.pack("<II", 0xffffffff, 1))
                start = time.perf_counter()
                proc = subprocess.run([runner, "--engine", engine, "--prefix", prefix, "--stats",
                                       "--arg", "0x4453504c", "--arg", str(phase), exe], env=env,
                                      capture_output=True, stdin=subprocess.DEVNULL, timeout=7)
                services, ops = verify(engine, phase, proc, expected)
                if phase == 2:
                    if state.exists():
                        raise SystemExit("temporary change persisted in an independent prefix")
                elif state.read_bytes() != struct.pack("<II", *((0xffffffff, 1) if phase == 3 else SAVED)):
                    raise SystemExit(f"{engine} phase {phase} unexpected saved display settings")
                print(f"Display {engine} phase {phase} verified {sizes[phase]} bytes, {services} services, "
                      f"{ops} instructions, no fallback, {1000 * (time.perf_counter() - start):.2f} ms")


if __name__ == "__main__":
    main()
