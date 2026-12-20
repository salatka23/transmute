// Freestanding binary80 and floating-environment exercise. No CRT, SDK,
// external DLL, compiler long-double semantics, or CPUID gate is required.
int _fltused;
static const unsigned long long large = 1ull << 62;
static const double three = 3.0, two = 2.0, large_power = 0x1p800;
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
    return resumed == (long long)large + 1 ? 0 : 5;
}
