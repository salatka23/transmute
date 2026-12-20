// The same owned C source is the macOS ARM64 Mono oracle and a separate,
// freestanding AMD64 guest DLL. Arguments use explicit Win64 scalar widths.
#if defined(_WIN32)
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

EXPORT int score16(const unsigned short *s, int start) {
    if (!s) return -1;
    unsigned sum = (unsigned)start;
    for (unsigned i = 0; s[i]; ++i) sum += (i+3)*s[i];
    return (int)sum;
}
EXPORT int score8(const unsigned char *s) {
    if (!s) return -1;
    unsigned sum = 0;
    for (unsigned i = 0; s[i]; ++i) sum += (i+1)*s[i];
    return (int)sum;
}
EXPORT int change_bytes(unsigned char *p, int count, int *sum, int start, int scale, int bias) {
    if (!sum || !p || count < 0) return 0;
    unsigned total = 0;
    for (int i = 0; i < count; ++i) {
        p[i] = (unsigned char)(p[i] + start + scale*i + bias);
        total += (i+1)*p[i];
    }
    *sum = (int)total;
    return 1;
}
EXPORT int nonzero_bool(void) { return 256; }
EXPORT int alias_refs(int *a, int *b) {
    if (!a || !b) return -1;
    *a += 4;
    *b *= 2;
    return a == b;
}
EXPORT int alias_arrays(unsigned *a, unsigned *b) {
    if (!a || !b) return -1;
    a[0] += 7;
    b[1] = a[0];
    return a == b;
}
EXPORT void widen(unsigned long long *number, short *result) {
    *number += 0x200000003ull;
    *result = -12;
}
EXPORT int rewrite(unsigned short *dst, int capacity) {
    if (!dst || capacity < 3 || dst[0] != 'x') return 0;
    dst[0] = 'A';
    dst[1] = 0x3a9;
    dst[2] = 0;
    return 2;
}
