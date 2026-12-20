// The same freestanding source is compiled with the same LLVM and optimization
// switches for ARM64 Mach-O and AMD64 PE. Each round depends on the last.
unsigned entry(unsigned value, unsigned rounds) {
    for (unsigned i = 0; i < rounds; ++i) {
        value ^= value >> 13;
        value *= 0x9e3779b1u;
        value += 0x6a09e667u;
        value = (value << 7) | (value >> 25);
    }
    return value;
}
