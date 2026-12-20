"""Known answers from scalar Python with explicit unsigned 32-bit arithmetic."""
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


if __name__ == "__main__":
    for name, result in checksums():
        print(f"{name} {result:08x}")
