"""Known answers from scalar Python with explicit unsigned 32-bit arithmetic."""
import struct

MASK = (1 << 32) - 1
SEED = 0x12345678
N = 131072


def rot(x, n):
    return ((x << n) & MASK) | (x >> (32 - n))


def checksums():
    data = [((i + 1) * 0x9E3779B1 ^ i * 0x6A09E667) & MASK for i in range(1024)]
    v = SEED
    for _ in range(2 * N):
        v = rot(((v ^ (v >> 13)) * 0x9E3779B1 + 0x6A09E667) & MASK, 7)
    yield "register", v
    v = SEED
    for i in range(N):
        v = (rot(v ^ data[v & 1023], 9) + i) & MASK
    yield "indexed", v
    v = SEED
    for i in range(N):
        if v & 256:
            v = (rot(v, 11) + i * 0x9E3779B1) & MASK
        else:
            v = (rot(v ^ i, 19) * 0x6A09E667) & MASK
    yield "calls", v
    lanes = []
    for lane in range(4):
        v = SEED + lane
        for _ in range(N):
            v ^= v << 13 & MASK
            v ^= v >> 17
            v ^= v << 5 & MASK
        lanes.append(v)
    yield "vector", sum(lanes) & MASK

    # The exact partial sums are all below 2**24. Compute them with Python
    # integers, using IEEE binary32 bits only for the integer-load kernel.
    rounds = N-1
    data = [(i*17+5)%23-11 for i in range(1024)]
    for name in ("add_reg", "fma_reg", "add_mem", "fma_mem", "int_mem"):
        result = []
        for lane in range(4):
            values = data[lane::4]
            a, b = values[SEED % 256], values[(SEED+7) % 256]
            if name == "int_mem":
                raw = [struct.unpack("<I", struct.pack("<f", v))[0] for v in values]
                total = SEED + lane + sum(raw[i % 256] for i in range(rounds))
            else:
                multiplier = b if name.startswith("fma") else 1
                bound = max(abs(v*multiplier) for v in values) * rounds
                assert bound < (1 << 24)
                total = (a*rounds if name.endswith("_reg") else
                         sum(values[i % 256] for i in range(rounds))) * multiplier
            result.append(total)
        x, y, z, w = result
        yield name, (x*17 ^ y*257 ^ z*65537 ^ w*16777619) & MASK


if __name__ == "__main__":
    for name, result in checksums():
        print(f"{name} {result:08x}")
