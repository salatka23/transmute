// Inputs are passed in the first two Win64 argument registers by the test
// harness. Unsigned arithmetic intentionally wraps at the 32-bit boundary.
typedef unsigned u32;
u32 entry(u32 input, u32 salt) {
    u32 a = input * 37u + salt;
    u32 b = (a >> 7) ^ (a << 11);
    return (b ^ 0x5a12b37du) + 3u;
}
