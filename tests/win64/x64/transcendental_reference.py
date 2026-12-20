"""Check F2XM1, FYL2X and FYL2XP1 against independently rounded Decimal results.

python3 -B tests/win64/x64/transcendental_reference.py build-darwin/win64_x87_tests 20000
"""
from decimal import Decimal, localcontext
import random
import subprocess
import sys
import time

from binary80_reference import BIAS, DE, HIGH, encode, operand

SIGN = 1 << 15
TWO = Decimal(2)


def sample(rng, op):
    if op == 7:
        # Positive x. Include the two binary80 neighbors of 1, plus exact
        # powers whose products have true ties and exactly representable results.
        sig, exp = operand(rng)
        return rng.choice([(sig, exp & 32767), (HIGH + 1, BIAS), (2*HIGH - 1, BIAS-1),
                           (HIGH, rng.randrange(1, 32767)), (rng.randrange(HIGH, 2*HIGH), BIAS)])
    # Largest binary80 argument within FYL2XP1's domain is floor((1-sqrt(2)/2)*2**65).
    boundary = (2*HIGH-1, BIAS-1) if op == 6 else (0x95f619980c4336f7, BIAS-2)
    sig, exp = rng.choice([boundary, (1, 0), (HIGH-1, 0), (HIGH, 1),
                           (rng.randrange(HIGH, 2*HIGH), BIAS-rng.randrange(3, 150)),
                           (rng.randrange(HIGH, 2*HIGH), rng.randrange(1, BIAS-2)),
                           (rng.randrange(HIGH, 2*HIGH), BIAS-(1 if op == 6 else 3))])
    return sig, exp | rng.choice([0, SIGN])


def expected(op, mode, x, y, ln2):
    a, b = x[0], y[0]
    ea, eb = x[1] & 32767, y[1] & 32767
    flags = DE if not ea or (op != 6 and not eb) else 0
    ea, eb = max(1, ea)-BIAS-63, max(1, eb)-BIAS-63
    sign = bool(x[1] & SIGN)
    if op == 7 and not (a & (a-1)):
        exponent = ea+a.bit_length()-1
        if not exponent:
            return 0, y[1] & SIGN, flags
        num, den, power, sign = abs(exponent), 1, 0, exponent < 0
    else:
        z = (-a if sign else a) * TWO**ea
        tiny = abs(z) < TWO**-200
        # At |z| < 2**-200 the linear term's relative error is below 2**-199.
        # This avoids losing the whole answer to decimal cancellation at ±2**-16445.
        if op == 6:
            value = z*ln2 if tiny else (z*ln2).exp()-1
        elif op == 7:
            value = z.ln()/ln2
        else:
            value = z/ln2 if tiny else (1+z).ln()/ln2
        num, den = abs(value).as_integer_ratio()
        power, sign = 0, value < 0
    if op != 6:
        num *= b
        power += eb
        sign ^= bool(y[1] & SIGN)
    return encode(num, den, power, sign, flags, 64, mode)


def main():
    start = time.monotonic()
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 3072
    seed = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x87e2109
    if count <= 0:
        raise ValueError("sample count must be positive")
    rng = random.Random(seed)
    rows, answers = [], []
    with localcontext() as ctx:
        ctx.prec = 150
        ln2 = TWO.ln()
        for i in range(count):
            op = 6 + i % 3
            mode, pc = i // 3 % 4, (0, 2, 3)[i // 12 % 3]
            x, y = sample(rng, op), operand(rng)
            control = 0x7f | (pc << 8) | (mode << 10)
            rows.append(f"{op} {control} {x[0]} {x[1]} {y[0]} {y[1]}\n")
            answers.append(expected(op, mode, x, y, ln2))
    before = time.monotonic()
    output = subprocess.check_output([sys.argv[1], "--binary80"], input="".join(rows), text=True)
    elapsed = time.monotonic()-before
    results = output.splitlines()
    if len(results) != count:
        raise RuntimeError(f"received {len(results)} results for {count} cases")
    for index, (line, answer) in enumerate(zip(results, answers)):
        actual = tuple(map(int, line.split()))
        if actual != answer:
            raise AssertionError(f"seed={seed:#x} case={index} input={rows[index].strip()} "
                                 f"expected={answer} actual={actual}")
    print(f"seed={seed:#x} x87-transcendentals={count} mismatches=0 fallback=0 "
          f"dual-engine-seconds={elapsed:.3f} total-seconds={time.monotonic()-start:.3f}")


if __name__ == "__main__":
    main()
