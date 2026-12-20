// Freestanding binary80 and floating-environment exercise. No CRT, SDK,
// external DLL, compiler long-double semantics, or CPUID gate is required.
int _fltused;
static const unsigned long long large = 1ull << 62;
static const double three = 3.0, two = 2.0;
static unsigned char saved[512] __attribute__((aligned(16)));

unsigned entry(void) {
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
    return equal ? 0 : 3;
}
