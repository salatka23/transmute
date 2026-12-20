// Identical source and -O2 switches for arm64 Mach-O and AMD64 COFF.
// Inputs are supplied at runtime by a separate translation unit.
typedef unsigned lanes __attribute__((vector_size(16)));

static __attribute__((noinline)) unsigned mix_left(unsigned x, unsigned i) {
    return ((x << 11) | (x >> 21)) + i * 0x9e3779b1u;
}

static __attribute__((noinline)) unsigned mix_right(unsigned x, unsigned i) {
    x ^= i;
    return ((x << 19) | (x >> 13)) * 0x6a09e667u;
}

unsigned suite(unsigned x, unsigned rounds, unsigned kind, const unsigned* data) {
    if (kind == 1) {
        for (unsigned i = 0; i < rounds; ++i) {
            x ^= data[x & 1023];
            x = ((x << 9) | (x >> 23)) + i;
        }
    } else if (kind == 2) {
        for (unsigned i = 0; i < rounds; ++i)
            x = (x & 256) ? mix_left(x, i) : mix_right(x, i);
    } else {
        lanes v = { x, x + 1, x + 2, x + 3 };
        for (unsigned i = 0; i < rounds; ++i) {
            v ^= v << 13;
            v ^= v >> 17;
            v ^= v << 5;
        }
        x = v[0] + v[1] + v[2] + v[3];
    }
    return x;
}
