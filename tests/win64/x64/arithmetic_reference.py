"""Exact signed rational arithmetic and comparison oracles for SSE and AVX.

python3 -B tests/win64/x64/arithmetic_reference.py build-darwin/win64_neon_fp_tests 100000 0xb1a55
"""
import math
from typing import NamedTuple

from conversion_reference import chunks, exceptions, verify


class Form(NamedTuple):
    opcode: bytes
    op: str
    bits: int
    lanes: int
    vex: bool
    predicate: int = 0


def forms():
    prefixes = (b"", b"\x66", b"\xf3", b"\xf2")
    for pp, bits in enumerate((32, 64, 32, 64)):
        scalar = pp >= 2
        for size in ((0, 128) if scalar else (0, 128, 256)):
            # Use XMM0 as both VEX.vvvv source and destination, including
            # the unary SQRT forms whose encoded vvvv must be all ones.
            prefix = bytes((0xc5, 0xf8 | pp | 4 * (size == 256))) if size else prefixes[pp] + b"\x0f"
            lanes = 1 if scalar else (size or 128) // bits
            for op, byte in (("add", 0x58), ("sub", 0x5c), ("mul", 0x59), ("div", 0x5e),
                             ("sqrt", 0x51), ("min", 0x5d), ("max", 0x5f)):
                yield Form(prefix + bytes((byte, 0xc1)), op, bits, lanes, bool(size))
            if size != 128 or scalar:
                for pred in range(32 if size else 8):
                    yield Form(prefix + bytes((0xc2, 0xc1, pred)), "cmp", bits, lanes, bool(size), pred)


def encode(numerator, denominator, negative, bits, csr, root=False):
    """Round |n|/d (or its square root) without a host floating-point cast."""
    frac, bias = (23, 127) if bits == 32 else (52, 1023)
    mode = csr >> 13 & 3
    away = mode == (1 if negative else 2)
    sign, unit = 1 << (bits - 1), 1 << frac
    output = negative * sign
    if not numerator:
        return output, 0
    power = numerator.bit_length() - denominator.bit_length()
    if numerator << max(0, -power) < denominator << max(0, power):
        power -= 1
    if root:
        power //= 2

    def round_at(exponent):
        shift = (frac - exponent) * (2 if root else 1)
        n, d = numerator << max(0, shift), denominator << max(0, -shift)
        q = n // d
        if root:
            q = math.isqrt(q)
            exact = n == q * q * d
            midpoint = 4 * n - (2 * q + 1) ** 2 * d
        else:
            exact = n == q * d
            midpoint = 2 * n - (2 * q + 1) * d
        if not exact and (away or (not mode and (midpoint > 0 or (not midpoint and q & 1)))):
            q += 1
        return q, not exact

    units, inexact = round_at(power)
    if units == 2 * unit:
        units, power = unit, power + 1
    if power > bias:
        return output | (sign - unit - (not (away or not mode))), 40
    if power < 1 - bias:
        if csr & 0x8800 == 0x8800:
            return output, 48
        units, inexact = round_at(1 - bias)
        return output | units, (16 if inexact or not csr & 0x800 else 0) | 32 * inexact
    return output | ((power + bias - 1) * unit + units), 32 * inexact


def lane(form, a, b, csr):
    # Intel SDM Vol. 1 §§4.9 and 11.5, Vol. 2 CMPPS/MINPS/MAXPS.
    bits, op = form.bits, form.op
    frac, bias = (23, 127) if bits == 32 else (52, 1023)
    sign = 1 << (bits - 1)
    unit = 1 << frac
    infinity, indefinite = sign - unit, 2 * sign - unit // 2
    if op == "sqrt":
        a = 0
    if csr & 64:
        if a & (sign - 1) < unit:
            a &= sign
        if b & (sign - 1) < unit:
            b &= sign
    x, y = a & (sign - 1), b & (sign - 1)
    xn, yn = bool(a & sign), bool(b & sign)
    nan = x > infinity or y > infinity
    snan = any(infinity < v < infinity + unit // 2 for v in (x, y))
    de = 2 if not nan and (0 < x < unit or 0 < y < unit) else 0
    if op in ("min", "max", "cmp"):
        left, right = (-x if xn else x), (-y if yn else y)
        if op == "cmp":
            relation = "U" if nan else "L" if left < right else "G" if left > right else "E"
            predicate = form.predicate
            accepts = ("E", "L", "LE", "U", "LGU", "EGU", "GU", "LEG",
                       "EU", "LU", "LEU", "", "LG", "EG", "G", "LEGU")
            signaling = bool(predicate & 16) != (predicate & 15 in (1, 2, 5, 6, 9, 10, 13, 14))
            mask = 2 * sign - 1 if relation in accepts[predicate & 15] else 0
            return mask, de | int(snan or nan and signaling)
        choose_first = left < right if op == "min" else left > right
        return a if not nan and choose_first else b, de | int(nan)
    if nan:
        return (a if x > infinity else b) | (unit // 2), int(snan)

    # Every finite binary value is an exact signed integer times the
    # smallest subnormal. This includes both signed zero encodings.
    def decode(v):
        e, f = divmod(v, unit)
        return (unit + f) << (e - 1) if e else f

    scale = 1 << (bias - 1 + frac)
    u, v = decode(x), decode(y)
    if op in ("add", "sub"):
        yn ^= op == "sub"
        if x == infinity and y == infinity and xn != yn:
            return indefinite, 1
        if x == infinity or y == infinity:
            return (xn if x == infinity else yn) * sign | infinity, de
        total = (-u if xn else u) + (-v if yn else v)
        negative = total < 0 if total else xn if xn == yn else (csr >> 13 & 3) == 1
        value, flags = encode(abs(total), scale, negative, bits, csr)
    elif op == "sqrt":
        if yn and y:
            return indefinite, 1
        if y == infinity:
            return b, 0
        value, flags = encode(v, scale, yn, bits, csr, root=True)
    elif op == "mul":
        if infinity in (x, y):
            if not x or not y:
                return indefinite, 1
            return (xn ^ yn) * sign | infinity, de
        value, flags = encode(u * v, scale * scale, xn ^ yn, bits, csr)
    elif op == "div":
        if x == y and x in (0, infinity):
            return indefinite, 1
        if x == infinity:
            return (xn ^ yn) * sign | infinity, de
        if not y:
            return (xn ^ yn) * sign | infinity, 4
        if y == infinity:
            return (xn ^ yn) * sign, de
        value, flags = encode(u, v, xn ^ yn, bits, csr)
    else:
        raise ValueError(op)
    return value, de | flags


def sample(rng, form, slot, block):
    bits = form.bits
    unit = 1 << (23 if bits == 32 else 52)
    sign = 1 << (bits - 1)
    one = (127 if bits == 32 else 1023) * unit
    inf = sign - unit
    selected = (0, 1, unit - 1, unit, unit + 1, inf - 1, inf, inf + 1, inf + unit // 2 + 17,
                one - 1, one, one + 1)
    pairs = ((unit + 1, one - 2), (unit, one - 1), (2 * unit - 1, one + unit),
             (inf + 1, inf + unit // 2 + 37), (inf + unit // 2 + 19, inf + 1),
             (1, inf + 1), (0, sign), (1, sign | 1), (inf, 0), (inf, sign | inf))
    csr = 0x1f80 | (rng.randrange(4) << 13) | rng.choice((0, 64, 32768, 32832))
    if block & 1:
        csr = (csr & ~(rng.randrange(64) << 7)) | rng.randrange(64)

    def number():
        return rng.getrandbits(bits) if rng.randrange(3) == 0 else rng.choice(selected) | rng.choice((0, sign))

    left, right = rng.getrandbits(256), rng.getrandbits(256)
    result, raised = 0, 0
    for i in range(form.lanes):
        a, b = pairs[block] if not i and block < len(pairs) else (number(), number())
        value, flags = lane(form, a, b, csr)
        bit = i * bits
        clear = ~(((1 << bits) - 1) << bit)
        left = (left & clear) | (a << bit)
        right = (right & clear) | (b << bit)
        result |= value << bit
        raised |= flags
    row = " ".join(map(str, (slot, csr, 0, *chunks(right), *chunks(left)))) + "\n"
    status, state = exceptions(csr, raised)
    keep = max(0, (1 << (128 if form.vex else 256)) - (1 << (bits * form.lanes)))
    output = left if status else (left & keep) | result
    return row, (status, state, 0x1122334455667788, *chunks(output))


if __name__ == "__main__":
    verify(list(forms()), sample, "--arithmetic", 14720, 0xb1a55)
