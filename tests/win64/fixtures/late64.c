#include "api.h"

// This library appears only at runtime. Observe its attach/detach through
// writes to a caller-supplied word, independent of the runtime's counters.
static unsigned state;
static unsigned *volatile sink;

int DllMain(handle module, u32 reason, void* reserved) {
    (void)module;
    (void)reserved;
    if (reason == 1) state = 0x1234;
    if (!reason && sink) *sink = 0x5678;
    return 1;
}

EXPORT unsigned observe(unsigned *target) {
    sink = target;
    *target = state;
    return state;
}
