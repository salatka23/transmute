#include "api.h"

static u32 caller, slot, expected_detach;
static void *marker;
static volatile u32 attached, detached;
static u32 expected_attaches=1;

EXPORT void observe_attaches(u32 count) { expected_attaches=count; }

EXPORT void observe_exit(u32 tls, void *token, u32 count) {
    caller=GetCurrentThreadId();
    slot=tls;
    marker=token;
    expected_detach=count;
}

int DllMain(handle dll, u32 reason, void *reserved) {
    if (reason==2) ++attached;
    if (reason==3) ++detached;
    if (!reason) {
        if (!reserved || attached!=expected_attaches || detached!=expected_detach)
            PRINT("incorrect DLL shutdown sequence\n");
        else if (caller!=GetCurrentThreadId() || TlsGetValue(slot)!=marker)
            PRINT("incorrect shutdown thread\n");
        else
            PRINT("process detach on caller\n");
    }
    return 1;
}
