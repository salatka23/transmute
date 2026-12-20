"""Check x64 scalar and packed SIMD conversions against exact integer arithmetic.

python3 tests/win64/x64/conversion_reference.py build-darwin/win64_neon_fp_tests 100000 0xc07e125
"""
import random
import subprocess
import sys
import time
from typing import NamedTuple


class Form(NamedTuple):
    opcode: bytes
    source: int   # Floating widths are positive, signed integer widths are negative.
    dest: int
    lanes: int
    truncate: bool
    vex: bool


def forms():
    prefixes = (b"", b"\x66", b"\xf3", b"\xf2")
    for pp, op, src, dst in (
            (1, 0x5a, 64, 32), (0, 0x5a, 32, 64),
            (0, 0x5b, -32, 32), (2, 0xe6, -32, 64),
            (1, 0x5b, 32, -32), (2, 0x5b, 32, -32),
            (3, 0xe6, 64, -32), (1, 0xe6, 64, -32)):
        for size in (0, 128, 256):  # legacy SSE, VEX.128, VEX.256
            prefix = bytes((0xc5, 0xf8 | pp | 4 * (size == 256))) if size else prefixes[pp] + b"\x0f"
            lanes = (size or 128) // max(abs(src), abs(dst))
            trunc = (op, pp) in ((0x5b, 2), (0xe6, 1))
            yield Form(prefix + bytes((op, 0xc1)), src, dst, lanes, trunc, bool(size))
    for fp, pp in ((32, 2), (64, 3)):
        for vex in (False, True):
            for op, integer in ((0x5a, 0), (0x2a, 32), (0x2a, 64),
                                (0x2c, 32), (0x2c, 64), (0x2d, 32), (0x2d, 64)):
                if vex:
                    base = 0x78 if op in (0x2c, 0x2d) else 0x68  # reserved or XMM2
                    prefix = bytes((0xc4, 0xe1, base | (0x80 if integer == 64 else 0) | pp))
                else:
                    prefix = prefixes[pp] + (b"\x48" if integer == 64 else b"") + b"\x0f"
                src = -integer if op == 0x2a else fp
                dst = 96 - fp if not integer else fp if op == 0x2a else -integer
                yield Form(prefix + bytes((op, 0xc1)), src, dst, 1, op == 0x2c, vex)


def rounded(magnitude, shift, mode, negative):
    denominator = 1 << max(0, shift)
    units, rest = divmod(magnitude << max(0, -shift), denominator)
    if rest:
        if mode == (1 if negative else 2) or (not mode and (
                2 * rest > denominator or (2 * rest == denominator and units & 1))):
            units += 1
    return units, bool(rest)


def lane(form, raw, csr):
    # Intel SDM Vol. 1 §§4.9, 11.5.2-3. Round with unbounded exponent
    # to classify overflow and tininess, then round the stored result.
    src, dst = form.source, form.dest
    mode = 3 if form.truncate else (csr >> 13) & 3
    negative = bool(raw >> (abs(src) - 1))
    sign = 1 << (abs(dst) - 1)
    frac = 23 if dst == 32 else 52
    bias = 127 if dst == 32 else 1023
    flags = 0
    if src < 0:
        mag, power = (1 << -src) - raw if negative else raw, 0
    else:
        fbits, fbias = (23, 127) if src == 32 else (52, 1023)
        exponent, fraction = divmod(raw & ((1 << (src - 1)) - 1), 1 << fbits)
        if exponent == 2 * fbias + 1:
            if dst < 0:
                return sign, 1
            base = negative * sign | (sign - (1 << frac))
            if not fraction:
                return base, 0
            payload = (fraction << frac) >> fbits
            return base | payload | (1 << (frac - 1)), int(fraction < 1 << (fbits - 1))
        if not exponent and fraction:
            if csr & 64:
                fraction = 0
            elif dst > 0:
                flags = 2
        mag = fraction + ((1 << fbits) if exponent else 0)
        power = max(exponent, 1) - fbias - fbits
    if not mag:
        return (sign if negative and dst > 0 else 0), flags
    if dst < 0:
        integer, inexact = rounded(mag, -power, mode, negative)
        if integer > sign - (not negative):
            return sign, 1
        return (-integer if negative else integer) % (2 * sign), 32 * inexact

    shift = mag.bit_length() - 1 - frac
    units, inexact = rounded(mag, shift, mode, negative)
    exponent = power + shift + frac
    if units == 2 << frac:
        exponent += 1
        units >>= 1
    if exponent > bias:
        infinite = not mode or mode == (1 if negative else 2)
        return negative * sign | (sign - (1 << frac) - (not infinite)), flags | 40
    if exponent < 1 - bias:
        units, inexact = rounded(mag, 1 - bias - frac - power, mode, negative)
        if csr & 0x800 and csr & 0x8000:
            return negative * sign, flags | 48
        if inexact or not csr & 0x800:
            flags |= 16
        return negative * sign | units, flags | 32 * inexact
    return negative * sign | (((exponent + bias - 1) << frac) + units), flags | 32 * inexact


def chunks(value):
    return tuple((value >> shift) & ((1 << 64) - 1) for shift in range(0, 256, 64))


def exceptions(csr, raised):
    if raised & 7 & ~(csr >> 7):
        raised &= 7
    unmasked = raised & ~(csr >> 7)
    codes = (0xc0000090, 0xc000008d, 0xc000008e, 0xc0000091, 0xc0000093, 0xc000008f)
    status = codes[(unmasked & -unmasked).bit_length() - 1] if unmasked else 0
    return status, csr | raised


def sample(rng, form, slot, block):
    src, dst = form.source, form.dest
    width, size = abs(src), abs(dst)
    sign = 1 << (width - 1)
    if src < 0:
        selected = (0, 1, sign - 1, (1 << 24) + 1, (1 << 24) + 3, 0)
    else:
        frac = 23 if src == 32 else 52
        unit = 1 << frac
        inf = sign - unit
        selected = (0, 1, unit - 1, unit, unit + 1, inf - 1, inf, inf + 1, inf + unit // 2 + 17)
        if src == 64:
            selected += (0x380fffffffffffff, 0x380ffffff0000000, 0x380fffffefffffff,
                         0x380fffffe0000000, 0x380fffffdfffffff, 0x36a0000000000000,
                         0x41dfffffffe00000, 0x41e0000000100000, 0x47f0000000000000)
    values = [rng.getrandbits(width) if rng.randrange(3) == 0 else
              rng.choice(selected) | rng.choice((0, sign)) for _ in range(form.lanes)]
    csr = 0x1f80 | (rng.randrange(4) << 13) | rng.choice((0, 64, 32768, 32832))
    if block == 0 and src == 64 and dst == 32:
        values, csr = [0x380fffffffffffff] + [0] * (form.lanes - 1), 0x1f80
    elif block & 1:
        csr = (csr & ~((rng.randrange(64)) << 7)) | rng.randrange(64)
    vector = sum(value << (i * width) for i, value in enumerate(values))
    rcx = values[0] if form.lanes == 1 and src < 0 else 0
    row = " ".join(map(str, (slot, csr, rcx, *chunks(vector)))) + "\n"

    result, raised = 0, 0
    for i, value in enumerate(values):
        converted, flags = lane(form, value, csr)
        result |= converted << (size * i)
        raised |= flags
    status, state = exceptions(csr, raised)
    rax = 0x1122334455667788
    low = int.from_bytes(b"\xa5" * 16, "little")
    high = int.from_bytes(b"\x5a" * 16, "little") << 128
    output = high | low
    if not status:
        if form.lanes == 1 and dst < 0:
            rax = result
        elif form.lanes == 1:
            merge = int.from_bytes(b"\xc3" * 16, "little") if form.vex else output
            output = (merge >> size << size) | result
        else:
            output = result | (0 if form.vex else high)
    return row, (status, state, rax, *chunks(output))


def verify(inputs, sample, option, default_count, default_seed):
    start = time.monotonic()
    count = int(sys.argv[2]) if len(sys.argv) > 2 else default_count
    seed = int(sys.argv[3], 0) if len(sys.argv) > 3 else default_seed
    if count <= 0:
        raise ValueError("sample count must be positive")
    rng = random.Random(seed)
    header = str(len(inputs)) + "\n" + "".join(
        f"{int.from_bytes(f.opcode, 'little')} {len(f.opcode)}\n" for f in inputs)
    rows, expected = zip(*(sample(rng, inputs[i % len(inputs)], i % len(inputs), i // len(inputs))
                           for i in range(count)))
    output = subprocess.check_output([sys.argv[1], option], input=header + "".join(rows), text=True)
    results = output.splitlines()
    if len(results) != count:
        raise RuntimeError(f"received {len(results)} results for {count} cases")
    for index, (line, answer) in enumerate(zip(results, expected)):
        actual = tuple(map(int, line.split()))
        if actual != answer:
            raise AssertionError(f"seed={seed:#x} case={index} form={inputs[index % len(inputs)]} "
                                 f"input={rows[index].strip()} expected={answer} actual={actual}")
    faults = sum(bool(a[0]) for a in expected)
    print(f"seed={seed:#x} forms={len(inputs)} jit={count-faults} faults={faults} "
          f"mismatches=0 fallback=0 seconds={time.monotonic()-start:.3f}")


if __name__ == "__main__":
    verify(list(forms()), sample, "--convert", 10400, 0xc07e125)
