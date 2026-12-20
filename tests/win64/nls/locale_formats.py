"""Supply decimal inputs to the freestanding PE and verify the raw A/W/Ex buffers."""
from decimal import Decimal, ROUND_HALF_UP, localcontext
import json
from pathlib import Path
import random
import re
import struct
import subprocess
import sys
import tempfile
import time
from typing import NamedTuple


# Fixed little-endian records shared only with the guest fixture. No expected
# strings or lengths are given to the PE.
RECORD = struct.Struct("<6I80s")
DEFAULT = 0xffffffff


class Case(NamedTuple):
    currency: bool
    digits: int
    leading: int
    grouping: int
    negative: int
    positive: int
    value: str


def cases():
    rng = random.Random(0x409)
    for money in (False, True):
        for value in ("0", "-0", "1", "12.", ".5", "-.005", "-.0049999", "2.675",
                      "999.995", "-12345.005", "000120000.00001", "9007199254740993.125",
                      "9" * 60 + ".999", "-" + "1234567890" * 6 + ".9999"):
            yield Case(money, DEFAULT, 1, 3, 0 if money else 1, 0, value)
        orders = 16 if money else 5
        for negative in range(orders):
            yield Case(money, 2, 1, 32, negative, 0, "-123456789.125")
        if money:
            for positive in range(4):
                yield Case(True, 2, 0, 0, 0, positive, ".375")
        for digits in range(10):
            for leading in range(2):
                for grouping in (*range(10), 30, 32, 320, 3210):
                    # Decimal strings both shorter and much longer than a
                    # floating-point significand. Vary ties and their sign.
                    integer = str(rng.randrange(1, 10 ** rng.randrange(1, 45)))
                    fraction = str(rng.randrange(10**digits)).zfill(digits) if digits else ""
                    value = rng.choice(("", "-")) + integer + "." + fraction + rng.choice(("49", "5", "99"))
                    yield Case(money, digits, leading, grouping, rng.randrange(orders),
                               rng.randrange(4) if money else 0, value)
                for value in ("-.0001", ".5", "0.9999999995", "-000999.9999999995"):
                    yield Case(money, digits, leading, 3, 1, 0, value)


def grouped(integer, grouping, separator):
    if not grouping:
        return integer
    if grouping == 3:
        return format(int(integer), ",d").replace(",", separator)
    # Match the positions of group boundaries by the number of digits to
    # their right. A trailing zero means a finite sequence of boundaries.
    if grouping == 32:
        suffix = r"(?:\d{2})*\d{3}"
    elif grouping % 10 == 0:
        lengths = {30: (3,), 320: (3, 5), 3210: (3, 5, 6)}[grouping]
        suffix = "(?:" + "|".join(fr"\d{{{n}}}" for n in lengths) + ")"
    else:
        suffix = fr"(?:\d{{{grouping}}})+"
    return re.sub(fr"(?<=\d)(?={suffix}$)", separator, integer)


def reference(case):
    default = case.digits == DEFAULT
    digits = 2 if default else case.digits
    decimal, separator, unit = (".", ",", "$") if default else ("٫·", "\u202f", "💶€")
    with localcontext() as ctx:
        ctx.prec = 100
        value = Decimal(case.value).quantize(Decimal(1).scaleb(-digits), rounding=ROUND_HALF_UP)
        whole, _, fraction = format(abs(value), "f").partition(".")
    amount = grouped(whole, case.grouping, separator)
    if digits:
        if not case.leading and whole == "0":
            amount = ""
        amount += decimal + fraction
    n, s = amount, unit
    if not case.currency:
        if value >= 0:
            return amount
        return (f"({n})", f"-{n}", f"- {n}", f"{n}-", f"{n} -")[case.negative]
    if value >= 0:
        return (s+n, n+s, f"{s} {n}", f"{n} {s}")[case.positive]
    return (f"({s}{n})", f"-{s}{n}", f"{s}-{n}", f"{s}{n}-",
            f"({n}{s})", f"-{n}{s}", f"{n}-{s}", f"{n}{s}-",
            f"-{n} {s}", f"-{s} {n}", f"{n} {s}-", f"{s} {n}-",
            f"{s} -{n}", f"{n}- {s}", f"({s} {n})", f"({n} {s})")[case.negative]


def vectors():
    assert RECORD.size == 104
    assert reference(Case(False, DEFAULT, 1, 3, 1, 0, "999.995")) == "1,000.00"
    assert reference(Case(True, DEFAULT, 1, 3, 0, 0, "-2.675")) == "($2.68)"
    assert reference(Case(True, 2, 0, 32, 15, 2, "-123456789.125")) == "(12 34 56 789٫·13 💶€)"
    assert reference(Case(False, 2, 0, 0, 2, 0, "-0.127")) == "- ٫·13"
    assert grouped("123456789", 30, ",") == "123456,789"
    assert grouped("123456789", 320, ",") == "1234,56,789"
    assert grouped("123456789", 3210, ",") == "123,4,56,789"
    data = bytearray()
    outputs = []
    for case in cases():
        number = case.value.encode("ascii")
        assert len(number) < 80
        data.extend(RECORD.pack(*case[:-1], number))
        text = reference(case) + "\0"
        for variant, codec in (("A", "utf-8"), ("W", "utf-16le"), ("Ex", "utf-16le")):
            outputs.append((case, variant, text.encode(codec)))
    return data, outputs


def verify(actual, outputs):
    offset = 0
    for case, variant, expected in outputs:
        observed = actual[offset:offset+len(expected)]
        if observed != expected:
            raise AssertionError(f"{variant} {case} at byte {offset}: expected {expected!r}, got {observed!r}")
        offset += len(expected)
    if offset != len(actual):
        raise AssertionError(f"unexpected {len(actual) - offset} extra bytes")


def main():
    start = time.perf_counter()
    data, outputs = vectors()
    expected = b"".join(row[2] for row in outputs)
    verify(expected, outputs)
    count = len(data) // RECORD.size
    print(f"NLS reference {count} cases, {len(outputs)} buffers, {len(expected)} bytes, "
          f"{(time.perf_counter() - start) * 1000:.2f} ms")
    if sys.argv[1:] == ["--reference"]:
        return
    runner, fixture, scratch = map(Path, sys.argv[1:])
    for engine in ("jit", "interp"):
        with tempfile.TemporaryDirectory(dir=scratch) as root:
            (Path(root) / "vectors.bin").write_bytes(data)
            start = time.perf_counter()
            result = subprocess.run([runner, "--engine", engine, "--prefix", root, "--stats", fixture],
                                    stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
            duration = (time.perf_counter() - start) * 1000
            if result.returncode:
                try:
                    line = json.loads(result.stderr)["exit_code"]
                except (ValueError, KeyError):
                    line = result.returncode
                raise SystemExit(f"NLS {engine} failed at guest line {line}, "
                                 f"{len(result.stdout)} output bytes, {result.stderr[-500:]!r}")
            verify(result.stdout, outputs)
            stats = json.loads(result.stderr)
            assert not stats["exit_code"] and not stats["exceptions"] and not stats["fallback"], stats
            assert bool(stats["jit_instructions"]) == (engine == "jit"), stats
            assert bool(stats["interpreted"]) == (engine == "interp"), stats
            assert stats["callbacks"] >= 40, stats
            print(f"NLS {engine} {count} cases, {stats['callbacks']} callbacks, "
                  f"{stats['services']} services, no fallback, {duration:.2f} ms")


if __name__ == "__main__":
    main()
