#include "api.h"

static unsigned attached;
static unsigned *volatile relocated = &attached;

int DllMain(handle module, u32 reason, void* reserved) {
    (void)reserved;
    if (reason == 1) {
        if (!module || relocated != &attached || (u64)module == 0x140000000ULL) return 0;
        *relocated = 17;
    }
    if (!reason) *relocated = 0;
    return 1;
}

// Arguments five and six are on the guest stack, past the home area.
unsigned combine(unsigned a, unsigned b, unsigned c, unsigned d, unsigned e, unsigned f) {
    return a + 2*b + 3*c + 4*d + 5*e + 6*f + *relocated;
}
