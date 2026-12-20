#include "api.h"

// An SEH filter above two native InitOnceExecuteOnce callbacks must see
// the original parameters before either guest termination handler runs.
typedef struct {
    u32 code, flags;
    u64 nested, address;
    u32 count;
    u64 args[15];
} Record;
typedef struct { Record *record; void *context; } Pointers;
static void *outer, *inner;
static volatile unsigned trace;
static NOINLINE void mark(unsigned digit) { trace=10*trace+digit; }

static int consume(Pointers *p) {
    Record *r=p->record;
    if (r->code!=0xe0000071 || r->flags || r->count!=1 || r->args[0]!=0x1234567887654321ULL)
        return 0;
    mark(3);
    return 1;
}
static int leaf(void *once, void *arg, void **context) {
    u64 value=0x1234567887654321ULL;
    mark(2);
    __try { RaiseException(0xe0000071,0,1,&value); }
    __finally { mark(4); }
    mark(9);
    return 0;
}
static int nested(void *once, void *arg, void **context) {
    mark(1);
    __try { InitOnceExecuteOnce(&inner,leaf,0,0); }
    __finally { mark(5); }
    mark(9);
    return 0;
}
static int success(void *once, void *arg, void **context) {
    mark(7);
    return 1;
}

unsigned entry(void) {
    __try { InitOnceExecuteOnce(&outer,nested,0,0); return 81; }
    __except (consume((Pointers*)__exception_info())) { mark(6); }
    if (trace!=123456 || inner || outer) return 82;
    if (!InitOnceExecuteOnce(&inner,success,0,0) || !InitOnceExecuteOnce(&outer,success,0,0)) return 83;
    if (trace!=12345677 || !inner || !outer) return 84;
    return PRINT("SEH across two native callbacks OK\n") ? 0 : 85;
}
