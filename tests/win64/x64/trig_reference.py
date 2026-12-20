"""Independent 150-place Decimal oracle for guest x87 circular functions.

The Intel SDM Vol. 1 §8.3.8 specifies a 66-significant-bit approximation
to pi for argument reduction. Keep that rounding separate from evaluating
the reduced argument and from rounding the final binary80 output.
"""
from decimal import Decimal as D, localcontext
import random
import subprocess
import sys
import time

from binary80_reference import BIAS, C1, DE, HIGH, encode, operand

SIN, COS, TAN, SINCOS, ATAN = range(9, 14)
SIGN = 1 << 15
TWO = D(2)


def agm_pi():
    # Gauss-Legendre iteration. Quadratic convergence more than suffices
    # for the 150 decimal digits used by the Taylor series below.
    a, b, t, scale = D(1), 1/TWO.sqrt(), D('0.25'), 1
    for _ in range(10):
        mean = (a+b)/2
        t -= scale*(a-mean)**2
        a, b = mean, (a*b).sqrt()
        scale *= 2
    return (a+b)**2/(4*t)


def sine_cosine(value, half_pi):
    quarter_turns = round(value/half_pi)
    x = value-quarter_turns*half_pi
    sine, cosine = x, D(1)
    power, factorial = D(1), 1
    for n in range(2, 200, 2):
        power *= -x*x
        factorial *= (n-1)*n
        cosine += power/factorial
        sine += power*x/(factorial*(n+1))
        if abs(power/factorial) < D('1e-145'):
            break
    return ((sine, cosine), (cosine, -sine), (-sine, -cosine), (-cosine, sine))[quarter_turns % 4]


def angle(x, y, pi):
    ratio = min(abs(x), abs(y))/max(abs(x), abs(y))
    # Repeated half-angle identities give a rapidly converging arctan series.
    for _ in range(5):
        ratio /= 1+(1+ratio*ratio).sqrt()
    value = term = ratio
    for n in range(3, 151, 2):
        term *= -ratio*ratio
        value += term/n
        if abs(term) < D('1e-145'):
            break
    value *= 32
    if abs(y) > abs(x):
        value = pi/2-value
    if x < 0:
        value = pi-value
    return -value if y < 0 else value


def sample(rng, op):
    if op == ATAN:
        x, y = operand(rng), operand(rng)
        if rng.randrange(2):
            x = rng.randrange(HIGH, 2*HIGH), BIAS | rng.choice([0, SIGN])
            y = rng.randrange(HIGH, 2*HIGH), (BIAS+rng.randrange(-3, 4)) | rng.choice([0, SIGN])
        return x, y
    # Include the two binary80 neighbors of pi/2 and extreme valid inputs.
    sig, exp = rng.choice([(HIGH, BIAS), (1, 0), (HIGH, 1), (2*HIGH-1, BIAS+62),
                           (0xc90fdaa22168c234+rng.randrange(-1, 3), BIAS+rng.randrange(0, 3)),
                           (rng.randrange(HIGH, 2*HIGH), BIAS+rng.randrange(-180, 63)),
                           (rng.randrange(HIGH, 2*HIGH), BIAS+rng.randrange(-3, 63)),
                           (rng.randrange(HIGH, 2*HIGH), rng.randrange(1, BIAS-180))])
    return (sig, exp | rng.choice([0, SIGN])), (HIGH, BIAS)


def expected(op, mode, x, y, pi, half_pi):
    ea, eb = x[1] & 32767, y[1] & 32767
    flags = DE if not ea or (op == ATAN and not eb) else 0
    ea, eb = max(1, ea)-BIAS-63, max(1, eb)-BIAS-63
    a = (-x[0] if x[1] & SIGN else x[0])*TWO**ea
    b = (-y[0] if y[1] & SIGN else y[0])*TWO**eb

    def rounded(value):
        return encode(*abs(value).as_integer_ratio(), 0, value < 0, flags, 64, mode)

    # At |t| < 2^-180 only the side of the nearest exactly representable
    # value matters. Use a rational perturbation well below an ulp to retain
    # that side for directed rounding, even down to a 2^-16445 subnormal.
    tiny = TWO**-180
    scale = 1 << 240
    if op == ATAN:
        if a > 0 and abs(b) < a*tiny:
            return encode(y[0]*(scale-1), x[0], eb-ea-240, b < 0, flags, 64, mode)
        return rounded(angle(a, b, pi))
    if abs(a) < tiny:
        sine = encode(x[0]*(scale-1), 1, ea-240, a < 0, flags, 64, mode)
        cosine = encode(scale-1, 1, -240, False, flags, 64, mode)
        tangent = encode(x[0]*(scale+1), 1, ea-240, a < 0, flags, 64, mode)
    else:
        s, c = sine_cosine(a, half_pi)
        sine, cosine, tangent = rounded(s), rounded(c), rounded(s/c)
    if op == SIN:
        return sine
    if op == COS:
        return cosine
    if op == TAN:
        return *tangent, HIGH, BIAS
    # For the two-result form the top (cosine) provides C1.
    return sine[0], sine[1], (sine[2] & ~C1) | cosine[2], cosine[0], cosine[1]


def main():
    start = time.monotonic()
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 2560
    seed = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x870de6
    if count <= 0:
        raise ValueError("sample count must be positive")
    rng = random.Random(seed)
    rows, answers = [], []
    with localcontext() as ctx:
        ctx.prec = 150
        pi = agm_pi()
        half_pi = D(round(pi*TWO**64))*TWO**-65
        for i in range(count):
            op = SIN + i % 5
            mode, pc = i // 5 % 4, (0, 2, 3)[i // 20 % 3]
            x, y = sample(rng, op)
            control = 0x7f | (pc << 8) | (mode << 10)
            rows.append(f"{op} {control} {x[0]} {x[1]} {y[0]} {y[1]}\n")
            answers.append(expected(op, mode, x, y, pi, half_pi))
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
    print(f"seed={seed:#x} x87-trig={count} mismatches=0 fallback=0 "
          f"dual-engine-seconds={elapsed:.3f} total-seconds={time.monotonic()-start:.3f}")


if __name__ == "__main__":
    main()
