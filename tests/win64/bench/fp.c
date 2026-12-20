// Identical ARM64 / AMD64 input. Every product and partial sum is a
// representable integer below 2^24, regardless of accumulation order.
typedef float f4 __attribute__((vector_size(16)));
typedef unsigned u4 __attribute__((vector_size(16)));

#if defined(_WIN32)
int _fltused;
#endif

unsigned fp(unsigned seed, unsigned rounds, unsigned kind, const f4* data) {
    u4 result = {seed,seed+1,seed+2,seed+3};
    if (kind == 4) {
        for (unsigned i = 0; i < rounds; ++i)
            result += __builtin_bit_cast(u4,data[i & 255]);
    } else {
        const f4 a = data[seed & 255], b = data[(seed+7) & 255];
        f4 sum = {};
        if (kind == 0) {
            for (unsigned i = 0; i < rounds; ++i) sum += a;
        } else if (kind == 1) {
            for (unsigned i = 0; i < rounds; ++i) sum = __builtin_elementwise_fma(a,b,sum);
        } else if (kind == 2) {
            for (unsigned i = 0; i < rounds; ++i) sum += data[i & 255];
        } else {
            for (unsigned i = 0; i < rounds; ++i)
                sum = __builtin_elementwise_fma(data[i & 255],b,sum);
        }
        for (unsigned i = 0; i < 4; ++i) result[i] = (int)sum[i];
    }
    return result[0]*17u ^ result[1]*257u ^ result[2]*65537u ^ result[3]*16777619u;
}
