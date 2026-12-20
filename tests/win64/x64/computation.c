// Adapted from tests/fx/corpus/src/{fp_math,neon}.c. A freestanding guest
// checks CPU feature bits before dispatching to specialized math instructions.
int _fltused;
typedef float f32x8 __attribute__((vector_size(32)));
typedef float f32x4 __attribute__((vector_size(16)));
typedef int i32x4 __attribute__((vector_size(16)));
static volatile double third = 1.0 / 3.0, tenth = 0.1;
static volatile f32x4 values = {3e9f, -3e9f, -7.9f, __builtin_nanf("")};
static volatile f32x4 ties = {2.5f, 3.5f, -2.5f, 0.49999997f};
static f32x8 a[128], b[128];

static unsigned sse3(void) {
    static const f32x4 a = {1.f,2.f,-3.f,4.f};
    static const double fraction = -3.75;
    int sum, trunc;
    __asm__ volatile("movsldup %2, %%xmm0; movshdup %2, %%xmm1; addsubps %%xmm1, %%xmm0;"
                     "haddps %%xmm0, %%xmm0; haddps %%xmm0, %%xmm0; cvttss2si %%xmm0, %0;"
                     "fldl %3; fisttpl %1"
                     : "=r"(sum), "=m"(trunc) : "m"(a), "m"(fraction) : "xmm0","xmm1","st");
    // [-1,3,-7,1] sums to -4. FISTTP truncates independently of RC.
    return sum != -4 || trunc != -3;
}

static unsigned supplemental(void) {
    typedef unsigned char unaligned[16];
    typedef unsigned char x16[16] __attribute__((aligned(16)));
    static const unsigned char bytes[17] __attribute__((aligned(16))) = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    static const x16 indices = {3,2,1,0};
    static const x16 factors = {1,-2,3,-5};
    int out;
    __asm__ volatile("lddqu %1, %%xmm0; pshufb %2, %%xmm0; pmaddubsw %3, %%xmm0;"
                     "phaddw %%xmm0, %%xmm0; pextrw $0, %%xmm0, %0"
                     : "=r"(out) : "m"(*(const unaligned*)(bytes+1)), "m"(indices), "m"(factors) : "xmm0");
    // Reverse the low bytes and sum 4*1 + 3*(-2) + 2*3 + 1*(-5).
    return out != 0xffff;
}

static unsigned sse41(void) {
    static const unsigned char bytes[4] = {1,2,3,4};
    int out;
    __asm__ volatile("pmovzxbd %1, %%xmm0; cvtdq2ps %%xmm0, %%xmm0;"
                     "dpps $0xf1, %%xmm0, %%xmm0; cvttss2si %%xmm0, %0"
                     : "=r"(out) : "m"(bytes) : "xmm0");
    return out != 1 + 4 + 9 + 16;
}

static unsigned sse42(void) {
    static const char digits[16] __attribute__((aligned(16))) = "123456789";
    static const char pattern[16] __attribute__((aligned(16))) = "7";
    unsigned index;
    unsigned long long crc = ~0ULL;
    __asm__ volatile("movdqa %1, %%xmm0; pcmpestri $0, %2, %%xmm0"
                    : "=c"(index) : "m"(pattern),"m"(digits),"a"(1),"d"(9) : "xmm0","cc");
    __asm__ volatile("crc32q %1,%0; crc32b %2,%0" : "+r"(crc) : "m"(digits),"m"(digits[8]));
    // The first '7' is at index 6. The published Castagnoli check for
    // "123456789" uses an all-ones seed and a final inversion.
    return index != 6 || (crc ^ 0xffffffffu) != 0xe3069283u;
}

static unsigned avx_state(void) {
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0u));
    if (eax != 7 || edx) return 1;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(13u), "c"(1u));
    if (eax != 7 || ebx != 832 || ecx || edx) return 1; // XSAVEOPT, XSAVEC, XGETBV(1)
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(13u), "c"(2u));
    if (eax != 256 || ebx != 576 || ecx || edx) return 1;

    // The full YMM7 payload must survive a standard XSAVE64 image,
    // a register clear, and XRSTOR64. The header records both halves.
    static unsigned char area[832] __attribute__((aligned(64)));
    static const f32x8 lanes = {2,4,6,8,10,12,14,16};
    f32x8 restored;
    __asm__ volatile("vmovups %2, %%ymm7; xsave64 %1; vxorps %%ymm7, %%ymm7, %%ymm7;"
                     "xrstor64 %1; vmovups %%ymm7, %0"
                     : "=m"(restored), "+m"(area) : "m"(lanes), "a"(6u), "d"(0u) : "ymm7");
    if (area[512] != 6) return 1;
    for (int i = 0; i < 8; ++i) if (restored[i] != lanes[i]) return 1;

    // Probe active state after an explicit YMM write, then change that
    // register and save back into the area from the previous XRSTOR.
    __asm__ volatile("vmovups %2, %%ymm7; xgetbv"
                     : "=a"(eax), "=d"(edx) : "m"(lanes), "c"(1u) : "ymm7");
    if ((eax & 6) != 6 || edx) return 1;
    static const f32x8 changed = {-1,-3,-5,-7,-9,-11,-13,-15};
    __asm__ volatile("vmovups %2, %%ymm7; xsaveopt64 %1; vxorps %%ymm7, %%ymm7, %%ymm7;"
                     "xrstor64 %1; vmovups %%ymm7, %0"
                     : "=m"(restored), "+m"(area) : "m"(changed), "a"(6u), "d"(0u) : "ymm7");
    if (area[512] != 6) return 1;
    for (int i = 0; i < 8; ++i) if (restored[i] != changed[i]) return 1;

    // Compaction overwrites both header words. RFBM=6 selects SSE + AVX.
    __asm__ volatile("vmovups %2, %%ymm7; xsavec64 %1; vxorps %%ymm7, %%ymm7, %%ymm7;"
                     "xrstor64 %1; vmovups %%ymm7, %0"
                     : "=m"(restored), "+m"(area) : "m"(lanes), "a"(6u), "d"(0u) : "ymm7");
    if (area[512] != 6 || area[520] != 6 || area[527] != 0x80) return 1;
    for (int i = 0; i < 8; ++i) if (restored[i] != lanes[i]) return 1;
    return 0;
}

static unsigned avx2(void) {
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7u), "c"(0u));
    if (!(ebx & (1u << 5))) return 1;

    static const int values[] = {2,3,5,7,11,13,17,19};
    static const int indices[] = {-4,-3,3,0x40000000,1,-1,0,2};
    static const int active[] = {-1,-1,-2,99,-1,0,-1,-1};
    static const int counts[] = {1,2,3,4,0,31,32,1};
    int out[8], mask[8];
    __asm__ volatile("vmovdqu %3, %%ymm2; vmovdqu %4, %%ymm3; vpxor %%ymm1, %%ymm1, %%ymm1;"
                     "vpgatherdd %%ymm3, (%2,%%ymm2,4), %%ymm1; vpsllvd %5, %%ymm1, %%ymm1;"
                     "vpermd %%ymm1, %%ymm2, %%ymm1; vmovdqu %%ymm1, %0; vmovdqu %%ymm3, %1"
                     : "=m"(out), "=m"(mask) : "r"(values+4), "m"(indices), "m"(active),
                       "m"(counts), "m"(values) : "ymm1","ymm2","ymm3");
    // Gather [2,3,19,0,13,0,11,17], shift to [4,12,152,0,13,0,0,34],
    // then permute by the low three bits of each signed index.
    static const int expected[] = {13,0,0,4,12,34,4,152};
    for (int i = 0; i < 8; ++i) if (mask[i] || out[i] != expected[i]) return 1;
    return 0;
}

static unsigned half_roundtrip(void) {
    // Includes -0, maximum finite, smallest subnormal and rounding ties
    // whose lower candidate has an even or an odd significand.
    static const f32x8 source = {1,-2,65504,-0.f,0x1p-24f,0x1p-25f,0x1.002p0f,0x1.006p0f};
    static const unsigned short words[] = {0x3c00,0xc000,0x7bff,0x8000,1,0,0x3c00,0x3c02};
    static const unsigned singles[] = {0x3f800000,0xc0000000,0x477fe000,0x80000000,
                                       0x33800000,0,0x3f800000,0x3f804000};
    unsigned short packed[8];
    unsigned expanded[8];
    __asm__ volatile("vmovups %2, %%ymm1; vcvtps2ph $0, %%ymm1, %0;"
                     "vcvtph2ps %0, %%ymm2; vmovups %%ymm2, %1"
                     : "=m"(packed), "=m"(expanded) : "m"(source) : "ymm1","ymm2");
    for (unsigned i = 0; i < 8; ++i)
        if (packed[i] != words[i] || expanded[i] != singles[i]) return 1;
    return 0;
}

static unsigned bit_operations(void) {
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7u), "c"(0u));
    if ((ebx & 0x80108u) != 0x80108u) return 1; // BMI1, BMI2, ADX
    static const unsigned source = 0x20404000;
    unsigned result;
    __asm__ volatile("movbel %1, %%eax; tzcntl %%eax, %%ecx; blsil %%eax, %%edx;"
                     "pextl %%eax, %%eax, %%r8d; xorl %%r9d, %%r9d;"
                     "adcxl %%ecx, %%edx; adoxl %%r8d, %%edx"
                     : "=d"(result) : "m"(source) : "eax","ecx","r8","r9","cc");
    // 0x00404020 has three bits set. The lowest is at position five.
    return result != 32 + 5 + 7;
}

static unsigned cache_operations(void) {
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1u), "c"(0u));
    if (!(edx & (1u << 19)) || ((ebx >> 8) & 255) * 8 != 64) return 1;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7u), "c"(0u));
    if ((ebx & 0x01800000u) != 0x01800000u) return 1;
    static volatile unsigned char bytes[128] __attribute__((aligned(64)));
    bytes[0] = 7;
    bytes[63] = 42;
    bytes[64] = 91;
    __asm__ volatile("clflush (%0); clflushopt 63(%0); clwb 64(%0); sfence"
                     : : "r"(bytes) : "memory");
    return bytes[0] != 7 || bytes[63] != 42 || bytes[64] != 91;
}

unsigned entry(void) {
    // V8 and other AMD64 programs require the XMM baseline before
    // dispatching to any specialized math implementation.
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1u), "c"(0u));
    if ((edx & 0x07800000u) != 0x07800000u) return 7;
    if ((ecx & 0x00180201u) != 0x00180201u) return 9;
    if (sse3()) return 10;
    if (supplemental()) return 11;
    if (sse41()) return 12;
    if (sse42()) return 13;
    if ((ecx & 0x1c000000u) != 0x1c000000u || avx_state()) return 14;
    if (avx2()) return 15;
    if (!(ecx & (1u << 29)) || half_roundtrip()) return 16;
    if ((ecx & 0x401000u) != 0x401000u || bit_operations()) return 17; // FMA3, MOVBE

    if (cache_operations()) return 18;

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
