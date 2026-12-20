"""Check x87 arithmetic against exact Python rationals and integer square roots.

python3 tests/win64/x64/binary80_reference.py build-darwin/win64_x87_tests 100000 0x87f00dcafe
"""
from math import isqrt
import random
import subprocess
import sys
import time

DE, OE, UE, PE, C1 = 2, 8, 16, 32, 512
BIAS = 16383
HIGH = 1 << 63


def operand(rng):
    # Finite, nonzero arithmetic inputs. Dedicated C++ tests cover special
    # encodings, signed zero inputs and unmasked exception delivery.
    exponent = rng.choice([0, 1, 2, BIAS-1, BIAS, BIAS+1, 32766, rng.randrange(1, 32767)])
    if not exponent:
        significant = rng.choice([1, 2, 3, HIGH-1, rng.randrange(1, HIGH)])
    else:
        significant = rng.choice([HIGH, HIGH+1, 2*HIGH-1, rng.randrange(HIGH, 2*HIGH)])
    return significant, exponent | rng.choice([0, 32768])


def scale(numerator, denominator, power):
    """Multiply a ratio by 2**power without any floating-point conversion."""
    if power < 0:
        return numerator, denominator << -power
    return numerator << power, denominator


def round_units(numerator, denominator, negative, mode, root):
    """Round |value| / target ULP, or its square root, to an integer."""
    if root:
        n = isqrt(numerator // denominator)
        exact = n*n*denominator == numerator
        midpoint = 4*numerator - (2*n+1)**2 * denominator
    else:
        n, tail = divmod(numerator, denominator)
        exact = tail == 0
        midpoint = 2*tail - denominator
    if exact:
        return n, 0
    up = (mode == 0 and (midpoint > 0 or (midpoint == 0 and n % 2))) or (
        mode == 1 and negative) or (mode == 2 and not negative)
    return n + int(up), PE | (C1 if up else 0)


def expected(op, precision, mode, x, y):
    # An arbitrary-size ratio times an integer power of two gives the
    # exact answer before rounding, even for maximally separated exponents.
    root = op == 4
    a, b = x[0], y[0]
    ea, eb = x[1] & 32767, y[1] & 32767
    flags = DE if not ea or (not root and not eb) else 0
    ea, eb = max(1, ea) - BIAS - 63, max(1, eb) - BIAS - 63
    if op in (0, 1):
        power = min(ea, eb)
        left = (-a if x[1] & 32768 else a) << (ea-power)
        right = (-b if y[1] & 32768 else b) << (eb-power)
        value = left-right if op else left+right
        if not value:
            return 0, (mode == 1) << 15, flags
        num, den, negative = abs(value), 1, value < 0
    elif root:
        num, den, power, negative = a, 1, ea, False
    elif op == 5:
        # FSCALE truncates the exponent operand independently of RC.
        # At |shift| >= 2^17 no x87 finite input can remain in range.
        shift = min(1 << 17, (b << max(0, eb)) >> max(0, -eb))
        power = ea - shift if y[1] & 32768 else ea + shift
        num, den, negative, precision = a, 1, bool(x[1] & 32768), 64
    else:
        negative = bool((x[1] ^ y[1]) & 32768)
        num, den, power = (a*b, 1, ea+eb) if op == 2 else (a, b, ea-eb)

    return encode(num, den, power, negative, flags, precision, mode, root)


def encode(num, den, power, negative, flags, precision, mode, root=False):
    """Round a ratio times 2**power to the x87 destination, including range flags."""
    e = power + num.bit_length() - den.bit_length()
    scaled_num, scaled_den = scale(num, den, power-e)
    if scaled_num < scaled_den:
        e -= 1
    if root:
        e //= 2

    def round_at(exponent):
        shift = (precision-1-exponent) * (2 if root else 1)
        return round_units(*scale(num, den, power+shift), negative, mode, root)

    n, status = round_at(e)
    if n == 1 << precision:
        n //= 2
        e += 1
    if e > BIAS:
        infinity = mode == 0 or mode == (1 if negative else 2)
        n = 1 << (precision-1) if infinity else (1 << precision)-1
        e = BIAS + int(infinity)
        status = OE | PE | (C1 if infinity else 0)
    elif e < 1-BIAS:
        n, status = round_at(1-BIAS)
        if status & PE:
            status |= UE
        e = (n >= 1 << (precision-1)) - BIAS
    return n << (64-precision), (e+BIAS) | (negative << 15), flags | status


def main():
    start = time.monotonic()
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 4096
    seed = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x87f00dcafe
    if count <= 0:
        raise ValueError("sample count must be positive")
    rng = random.Random(seed)
    rows, answers = [], []
    for _ in range(count):
        pc, precision = rng.choice([(0, 24), (2, 53), (3, 64)])
        mode = rng.randrange(4)
        x, y = operand(rng), operand(rng)
        op = rng.randrange(6)
        if op == 5 and rng.randrange(2):
            y = y[0] | HIGH, (BIAS + rng.randrange(17)) | (y[1] & 32768)
        if op == 4:
            x = x[0], x[1] & 32767
        control = 0x7f | (pc << 8) | (mode << 10)
        rows.append(f"{op} {control} {x[0]} {x[1]} {y[0]} {y[1]}\n")
        answers.append(expected(op, precision, mode, x, y))
    output = subprocess.check_output([sys.argv[1], "--binary80"], input="".join(rows), text=True)
    results = output.splitlines()
    if len(results) != count:
        raise RuntimeError(f"received {len(results)} results for {count} cases")
    for index, (line, answer) in enumerate(zip(results, answers)):
        actual = tuple(map(int, line.split()))
        if actual != answer:
            raise AssertionError(f"seed={seed:#x} case={index} input={rows[index].strip()} "
                                 f"expected={answer} actual={actual}")
    print(f"seed={seed:#x} binary80={count} mismatches=0 fallback=0 seconds={time.monotonic()-start:.3f}")


if __name__ == "__main__":
    main()
