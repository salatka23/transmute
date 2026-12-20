"""Check all FMA3 forms with exact integer products, sums and IEEE rounding.

python3 tests/win64/x64/fma_reference.py build-darwin/win64_neon_fp_tests 100000 0xf3a5eed
"""
import random
import subprocess
import sys
import time


def expected(bits, form, lane, mxcsr, xyz):
    # Intel SDM Vol. 1, §§4.9 and 14.5, Tables 14-16 and 14-17.
    frac = 23 if bits == 32 else 52
    bias = 127 if bits == 32 else 1023
    sign = 1 << (bits - 1)
    unit = 1 << frac
    infinity = sign - unit
    quiet = unit // 2
    mode = (mxcsr >> 13) & 3
    nan = [v for v in xyz if (v & (sign - 1)) > infinity]
    if nan:
        return nan[0] | quiet, mxcsr | int(any(not v & quiet for v in nan))

    raw = [v & (sign - 1) for v in xyz]
    if mxcsr & 64:  # DAZ preserves the sign.
        raw = [0 if v < unit else v for v in raw]
    subtract = (form & 1) == (lane & 1) if form < 8 else bool(form & 2)
    product_negative = bool((xyz[0] ^ xyz[1]) & sign) != (form >= 12)
    addend_negative = bool(xyz[2] & sign) != subtract
    opposite = raw[2] == infinity and product_negative != addend_negative
    invalid = infinity in raw[:2] and (0 in raw[:2] or opposite)
    if invalid:
        return sign | infinity | quiet, mxcsr | 1
    if any(0 < v < unit for v in raw):
        mxcsr |= 2
    if infinity in raw:
        negative = product_negative if infinity in raw[:2] else addend_negative
        return negative * sign | infinity, mxcsr

    # Decode numbers as unsigned integers times exact powers of two.
    def decode(v):
        exponent, fraction = divmod(v, unit)
        return (fraction + unit if exponent else fraction), max(exponent, 1) - bias - frac

    (a, ea), (b, eb), (c, ec) = map(decode, raw)
    base = min(ea + eb, ec)
    product = a * b << (ea + eb - base)
    addend = c << (ec - base)
    total = (-product if product_negative else product) + (-addend if addend_negative else addend)
    if not total:
        negative = product_negative if product_negative == addend_negative else mode == 1
        return negative * sign, mxcsr

    # Intel SDM Vol. 1 §4.9.1.5 tests tininess *after* rounding
    # to the target precision with an unbounded exponent. If still
    # tiny, round the exact product/sum again to the gradual spacing.
    negative = total < 0
    away = mode == (1 if negative else 2)
    scale = abs(total).bit_length() - 1 + base

    def rounded(exponent):
        shift = exponent - frac - base
        denominator = 1 << max(shift, 0)
        integer, rest = divmod(abs(total) << max(-shift, 0), denominator)
        if rest and (away or mode == 0 and (2 * rest > denominator or
                                           (2 * rest == denominator and integer & 1))):
            integer += 1
        return integer, bool(rest)

    integer, inexact = rounded(scale)
    if scale + int(integer == 2 * unit) < 1 - bias:
        if mxcsr & 0x8000:
            return negative * sign, mxcsr | 48
        integer, inexact = rounded(1 - bias)
        return negative * sign | integer, mxcsr | (48 if inexact else 0)
    if inexact:
        mxcsr |= 32
    if integer == 2 * unit:
        integer = unit
        scale += 1
    if scale > bias:
        return negative * sign | (infinity if not mode or away else infinity - 1), mxcsr | 40
    return negative * sign | (scale + bias) * unit | (integer - unit), mxcsr


def case(rng, index):
    slot = index % 120
    bits = 64 if slot // 20 & 1 else 32
    size = 256 if slot // 10 & 1 else 128
    form = 6 + slot % 10
    lane = 0 if form >= 8 and form & 1 else rng.randrange(size // bits)
    sign, unit = 1 << (bits - 1), 1 << (23 if bits == 32 else 52)
    inf = sign - unit
    selected = (0, 1, unit - 1, unit, unit + 1, inf - 1, inf, inf + 1, inf + unit // 2 + 17)
    mxcsr = 0x1f80 | (rng.randrange(4) << 13) | rng.choice([0, 64, 32768, 32832])
    values = [rng.getrandbits(bits) if rng.randrange(2) else
              rng.choice(selected) | rng.choice([0, sign]) for _ in range(3)]
    order = ((0, 2, 1), (1, 0, 2), (1, 2, 0))[slot // 40]
    # Random exponents almost never put an inexact result within
    # one ulp of the normal/subnormal transition. Exercise both sides
    # of the midpoint, exact ties and cancellation by the third input.
    block = index // 120
    if block % 5 == 0:
        one = (127 if bits == 32 else 1023) * unit
        boundary = ((unit + 1, one - 2, 0), (unit, one - 1, 0),
                    (unit + 1, one - 3, 0), (unit + 1, one - 2, 1),
                    (2 * unit + 1, one - 2, unit), (unit, unit, unit),
                    (unit + 3, one - 5, 1), (unit - 1, one + 1, 0))
        batch = block // 5
        a, b, c = boundary[batch % len(boundary)]
        if batch:
            a |= rng.choice([0, sign])
            c |= rng.choice([0, sign])
        else:
            mxcsr = 0x1f80
        for position, raw in zip(order, (a, b, c)):
            values[position] = raw
    answer = expected(bits, form, lane, mxcsr, [values[i] for i in order])
    return f"{slot} {lane} {mxcsr} {values[0]} {values[1]} {values[2]}\n", answer


def main():
    start = time.monotonic()
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 12000
    seed = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0xf3a5eed
    if count <= 0:
        raise ValueError("sample count must be positive")
    rng = random.Random(seed)
    rows, answers = zip(*(case(rng, i) for i in range(count)))
    output = subprocess.check_output([sys.argv[1], "--fma"], input="".join(rows), text=True)
    results = output.splitlines()
    if len(results) != count:
        raise RuntimeError(f"received {len(results)} results for {count} cases")
    for index, (line, answer) in enumerate(zip(results, answers)):
        actual = tuple(map(int, line.split()))
        if actual != answer:
            raise AssertionError(f"seed={seed:#x} case={index} input={rows[index].strip()} "
                                 f"expected={answer} actual={actual}")
    print(f"seed={seed:#x} fma={count} mismatches=0 fallback=0 seconds={time.monotonic()-start:.3f}")


if __name__ == "__main__":
    main()
