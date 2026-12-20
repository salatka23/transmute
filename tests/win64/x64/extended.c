// Freestanding binary80 and floating-environment exercise. No CRT, SDK,
// external DLL or compiler long-double semantics are required.
int _fltused;
static const unsigned long long large = 1ull << 62;
static const double three = 3.0, two = 2.0, large_power = 0x1p800;
static unsigned char saved[512] __attribute__((aligned(16)));

unsigned entry(void) {
    unsigned eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1u), "c"(0u));
    if (!(edx & 1)) return 10; // x87 FPU present
    long long difference;
    unsigned short status;
    // 2^62 + 1 survives binary80 precision. A binary64 intermediate
    // instead rounds to 2^62 and would fail this cancellation test.
    __asm__ volatile(
        "fninit\n\t"
        "fildq %2\n\t"
        "fld1\n\t"
        "faddp\n\t"
        "fxsave64 %3\n\t"
        "fninit\n\t"
        "fxrstor64 %3\n\t"
        "fildq %2\n\t"
        "fsubrp\n\t"
        "fistpq %0\n\t"
        "fnstsw %1"
        : "=m"(difference), "=m"(status)
        : "m"(large), "m"(saved)
        : "memory", "st");
    if (difference != 1 || status != 0) return 1;
    unsigned long long root;
    __asm__ volatile(
        "fldl %1\n\t"
        "fsqrt\n\t"
        "fstpl %0"
        : "=m"(root) : "m"(two) : "st");
    if (root != 0x3ff6a09e667f3bcdull) return 2;
    // Compare 1/3*3 with 1 after the binary80 operations.
    unsigned char equal;
    __asm__ volatile(
        "fld1\n\t"
        "fdivl %1\n\t"
        "fmull %1\n\t"
        "fld1\n\t"
        "fucomip %%st(1), %%st\n\t"
        "sete %0\n\t"
        "fstp %%st(0)\n\t"
        "fninit"
        : "=qm"(equal) : "m"(three) : "st", "cc");
    if (!equal) return 3;
    // 2^800 modulo 3 = 1. FPREM only reduces part of the exponent
    // distance at a time, so repeat while condition bit C2 is set.
    unsigned long long remainder;
    __asm__ volatile(
        "fldl %1\n\t"
        "fldl %2\n"
        "1:\n\t"
        "fprem\n\t"
        "fnstsw %%ax\n\t"
        "testw $0x400, %%ax\n\t"
        "jnz 1b\n\t"
        "fstpl %0\n\t"
        "fstp %%st(0)\n\t"
        "fninit"
        : "=m"(remainder) : "m"(three), "m"(large_power) : "ax", "st", "cc");
    if (remainder != 0x3ff0000000000000ull) return 4;
    // The 108-byte legacy format uses contiguous ten-byte stack slots.
    // FNSAVE resets the x87 unit. FRSTOR must recover the pre-reset TOP.
    long long resumed;
    __asm__ volatile(
        "fildq %1\n\t"
        "fld1\n\t"
        "fnsave %2\n\t"
        "frstor %2\n\t"
        "faddp\n\t"
        "fistpq %0"
        : "=m"(resumed) : "m"(large), "m"(saved) : "memory", "st");
    if (resumed != (long long)large + 1) return 5;

    // The full 18-digit value needs 59 bits. FXTRACT exposes its
    // unbiased exponent before FSCALE reconstructs the original.
    static const unsigned char decimal[10] = {0x12,0x90,0x78,0x56,0x34,0x12,0x90,0x78,0x56,0x80};
    static const long long amount = -567890123456789012ll;
    unsigned char stored[10];
    long long decoded;
    int exponent;
    __asm__ volatile(
        "fninit\n\t"
        "fbld %4\n\t"
        "fxtract\n\t"
        "fxch %%st(1)\n\t"
        "fistl %2\n\t"
        "fxch %%st(1)\n\t"
        "fscale\n\t"
        "fstp %%st(1)\n\t"
        "fistpq %0\n\t"
        "fildq %5\n\t"
        "fbstp %1\n\t"
        "fnstsw %3"
        : "=m"(decoded), "=m"(stored), "=m"(exponent), "=m"(status)
        : "m"(decimal), "m"(amount) : "memory", "st");
    if (decoded != amount || exponent != 58 || status) return 6;
    for (unsigned i = 0; i < sizeof(stored); ++i) if (stored[i] != decimal[i]) return 7;

    // 2^-100 is too small to survive a separate binary80 addition to 1.
    // FYL2XP1 must still return log2(1 + 2^-100) with full relative precision.
    static const double half = 0.5, tiny = 0x1p-100;
    unsigned long long exp, log, log1p;
    __asm__ volatile(
        "fninit\n\t"
        "fldl %4\n\t"
        "f2xm1\n\t"
        "fstpl %0\n\t"
        "fldl %5\n\t"
        "fldl %6\n\t"
        "fyl2x\n\t"
        "fstpl %1\n\t"
        "fld1\n\t"
        "fldl %7\n\t"
        "fyl2xp1\n\t"
        "fstpl %2\n\t"
        "fld1\n\t"
        "ffreep %%st(0)\n\t"
        "fnstsw %3"
        : "=m"(exp), "=m"(log), "=m"(log1p), "=m"(status)
        : "m"(half), "m"(three), "m"(large_power), "m"(tiny) : "memory", "st");
    if (exp != 0x3fda827999fcef32ull || log != 0x40a2c00000000000ull ||
        log1p != 0x39b71547652b82feull || (status & 0x383f) != 0x20) return 8;

    // Check both outputs of FSINCOS, the extra 1.0 pushed by FPTAN,
    // atan2(1,1), and the signed cosine at the binary80 pi/2 neighbor.
    unsigned long long sin1, cos1, tan1, unit, angle, pole;
    __asm__ volatile(
        "fninit\n\t"
        "fld1\n\t"
        "fsincos\n\t"
        "fstpl %1\n\t"
        "fstpl %0\n\t"
        "fld1\n\t"
        "fptan\n\t"
        "fstpl %3\n\t"
        "fstpl %2\n\t"
        "fld1\n\t"
        "fld1\n\t"
        "fpatan\n\t"
        "fstpl %4\n\t"
        "fldpi\n\t"
        "fmull %7\n\t"
        "fcos\n\t"
        "fstpl %5\n\t"
        "fnstsw %6"
        : "=m"(sin1), "=m"(cos1), "=m"(tan1), "=m"(unit), "=m"(angle), "=m"(pole), "=m"(status)
        : "m"(half) : "memory", "st");
    if (sin1 != 0x3feaed548f090ceeull || cos1 != 0x3fe14a280fb5068cull ||
        tan1 != 0x3ff8eb245cbee3a6ull || unit != 0x3ff0000000000000ull ||
        angle != 0x3fe921fb54442d18ull || pole != 0xbbe0000000000000ull ||
        (status & 0x3c3f) != 0x20) return 9;
    return 0;
}
