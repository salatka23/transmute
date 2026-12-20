#include "api.h"

typedef int (*action)(void);
IMPORT action __dllonexit(action,action**,action**);
IMPORT void *malloc(u64);
IMPORT void free(void*);

static action *begin, *end;
static u32 *state;
static int one(void) { *state = 10 * *state + 1; return 0; }
static int two(void) { *state = 10 * *state + 2; return 0; }

EXPORT int setup(u32 *out) {
    state=out;
    *out=0;
    begin=end=malloc(2*sizeof(action));
    if (!begin) return 1;
    if (__dllonexit(one,&begin,&end)!=one || end-begin!=1 || begin[0]!=one) return 2;
    if (__dllonexit(two,&begin,&end)!=two || end-begin!=2 || begin[1]!=two) return 3;
    if (__dllonexit(one,&begin,&end)!=one || end-begin!=3 || begin[0]!=one ||
        begin[1]!=two || begin[2]!=one) return 4;
    action *bad=(action*)((u8*)begin+1);
    if (__dllonexit(two,&begin,&bad) || end-begin!=3) return 5;
    // The DLL owns the list. It invokes these functions in reverse order.
    return __dllonexit(two,&begin,&end)==two ? 0 : 6;
}

int DllMain(handle dll, u32 reason, void* reserved) {
    (void)dll;
    (void)reserved;
    if (!reason && begin) {
        while (end!=begin) (*--end)();
        free(begin);
        begin=end=0;
    }
    return 1;
}
