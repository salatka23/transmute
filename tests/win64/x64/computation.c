// Adapted from tests/fx/corpus/src/{fp_math,neon}.c. A freestanding guest
// deliberately issues FMA3, independent of the conservative CPUID profile.
int _fltused;
typedef float f32x8 __attribute__((vector_size(32)));
typedef float f32x4 __attribute__((vector_size(16)));
typedef int i32x4 __attribute__((vector_size(16)));
static volatile double third = 1.0 / 3.0, tenth = 0.1;
static volatile f32x4 values = {3e9f, -3e9f, -7.9f, __builtin_nanf("")};
static volatile f32x4 ties = {2.5f, 3.5f, -2.5f, 0.49999997f};
static f32x8 a[128], b[128];

unsigned entry(void) {
    // V8 and other AMD64 programs require the XMM baseline before
    // dispatching to any specialized math implementation.
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1u), "c"(0u));
    if ((edx & 0x07800000u) != 0x07800000u) return 7;

    // Run a four-element signed dot product in the physical MMX file.
    // EMMS must free all eight x87 slots for the following stack operation.
    static const short lhs[] = {1,2,-3,4}, rhs[] = {5,-6,7,8};
    int product, twice;
    __asm__ volatile("movq %2, %%mm0; pmaddwd %3, %%mm0; movq %%mm0, %%mm1;"
                     "psrlq $32, %%mm1; paddd %%mm1, %%mm0; movd %%mm0, %0; emms;"
                     "fld1; fld1; faddp; fistpl %1"
                     : "=r"(product), "=m"(twice) : "m"(lhs), "m"(rhs) : "mm0","mm1","st","st(1)");
    if (product != 5 - 12 - 21 + 32 || twice != 2) return 8;
    // Exact products of the rounded input constants require >53 bits.
    // Rounding before subtraction would return zero for both cases.
    if (__builtin_fma(third, 3.0, -1.0) != -0x1p-54) return 1;
    if (__builtin_fma(tenth, 10.0, -1.0) != 0x1p-54) return 2;
    const i32x4 trunc = __builtin_ia32_cvttps2dq(values);
    // x64's masked out-of-range conversion produces integer indefinite.
    if (trunc[0] != (int)0x80000000u || trunc[1] != (int)0x80000000u ||
        trunc[2] != -7 || trunc[3] != (int)0x80000000u) return 3;
    const i32x4 rounded = __builtin_ia32_cvtps2dq(ties);
    if (rounded[0] != 2 || rounded[1] != 4 || rounded[2] != -2 || rounded[3] != 0) return 4;

    for (int i = 0; i != 1024; ++i) {
        a[i / 8][i % 8] = (float)(i % 17 - 8) * 0.125f;
        b[i / 8][i % 8] = (float)(i % 13 + 8) * 0.0625f;
    }
    f32x8 acc = {};
    for (int i = 0; i != 128; ++i)
        acc = __builtin_elementwise_fma(a[i], b[i], acc);
    float dot = 0.0f;
    for (int i = 0; i != 8; ++i) dot += acc[i];
    // Exactly sum((i % 17 - 8) * (i % 13 + 8) for i in range(1024)) / 128.
    if (dot != -410.0f / 128.0f) return 5;
    const f32x8 ones = {1,1,1,1,1,1,1,1};
    const f32x8 sums = __builtin_ia32_dpps256(acc,ones,0xf1);
    return sums[0] + sums[4] == dot && sums[1] == 0.0f && sums[7] == 0.0f ? 0 : 6;
}
