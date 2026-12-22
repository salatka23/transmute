// x86 TSO message passing between guest threads. The producer publishes
// data with plain stores, then a flag. A consumer that reads the flag and
// then the data must never see data older than the flag (no store-store or
// load-load reordering). Plain ARM64 loads and stores allow both.
#include "api.h"

#define ROUNDS 400000u
#define LOOKS 1000u
#define CELLS 16u
static __declspec(align(64)) volatile u64 data[CELLS];
static __declspec(align(64)) volatile u64 flag;
static __declspec(align(64)) volatile u64 looks;
static volatile u32 done;

// At least ROUNDS, and more until the consumer has looked often enough: on a
// busy machine it may not run at all during the first ones.
static u32 producer(void* unused) {
    (void)unused;
    for (u64 i = 1; i <= ROUNDS || looks < LOOKS; ++i) {
        for (u32 k = 0; k < CELLS; ++k) data[k] = i;
        flag = i;
    }
    done = 1;
    return 0;
}

unsigned entry(void) {
    handle t = CreateThread(0, 0, producer, 0, 0, 0);
    if (!t) return 1;
    u64 stale = 0;
    while (!done) {
        const u64 f = flag;
        for (u32 k = 0; k < CELLS; ++k)
            if (data[k] < f) ++stale;
        if (f) ++looks;
    }
    if (WaitForSingleObject(t, 0xffffffff)) return 2;
    if (stale) return 3;
    if (flag < ROUNDS || looks < LOOKS) return 4;
    return PRINT("TSO message passing between guest threads OK\n") ? 0 : 5;
}
