#include "api.h"

// This code must never return into its own image after its last reference
// disappears. Keep the externally observable log in the caller's storage.
typedef void (*ExitWithModule)(handle,u32);
static ExitWithModule finish;
static handle self;
static volatile u32* log;
static u32 (*machine_code)(void);

int DllMain(handle module, u32 reason, void* reserved) {
    (void)reserved;
    if (reason == 1) self = module;
    if (log) *log = *log * 10 + reason;
    return 1;
}

EXPORT void configure(ExitWithModule fn, volatile u32* events, u32 (*generated)(void)) {
    finish = fn;
    machine_code = generated;
    log = events;
    *log = 1;
}

EXPORT u32 start(void* arg) {
    finish(self,machine_code() + (u32)(u64)arg);
    return 17;
}
