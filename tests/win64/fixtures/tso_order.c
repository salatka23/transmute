// x86 TSO message passing between guest threads. The producer publishes
// data with plain stores, then a flag. A consumer that reads the flag and
// then the data must never see data older than the flag (no store-store or
// load-load reordering). Plain ARM64 loads and stores allow both.
#include "api.h"

#define ROUNDS 400000u
#define CELLS 16u
static __declspec(align(64)) volatile u64 data[CELLS];
static __declspec(align(64)) volatile u64 flag;
static volatile u32 done;

static u32 producer(void* unused) {
    (void)unused;
    for (u64 i = 1; i <= ROUNDS; ++i) {
        for (u32 k = 0; k < CELLS; ++k) data[k] = i;
        flag = i;
    }
    done = 1;
    return 0;
}

unsigned entry(void) {
    handle t = CreateThread(0, 0, producer, 0, 0, 0);
    if (!t) return 1;
    u64 stale = 0, seen = 0;
    while (!done) {
        const u64 f = flag;
        for (u32 k = 0; k < CELLS; ++k)
            if (data[k] < f) ++stale;
        if (f) ++seen;
    }
    if (WaitForSingleObject(t, 0xffffffff)) return 2;
    if (stale) return 3;
    if (flag != ROUNDS || !seen) return 4;
    return PRINT("TSO message passing between guest threads OK\n") ? 0 : 5;
}
