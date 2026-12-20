#include "api.h"

// Force Clang to emit real AMD64 scope tables, language handler references,
// filters and a termination funclet. Assertions use NTSTATUS values.
typedef struct {
    u32 code, flags;
    u64 nested, address;
    u32 count;
    u64 args[15];
} Record;
typedef struct { Record *record; void *context; } Pointers;
static volatile unsigned trace;
static volatile int veh_hits;
static volatile u8 *volatile page;
static int vectored(void* p) {
    Pointers* pointers = p;
    if (pointers->record->code == 0xe0000043) {
        ++veh_hits;
        return -1;
    }
    return 0;
}
static NOINLINE int select_code(Pointers* p) {
    Record* r = p->record;
    if (r->code != 0xe0000042 || r->count != 2 || r->args[0] != 3 || r->args[1] != 7) return 0;
    trace = 1;
    return 1;
}
static NOINLINE void inner(void) {
    u64 args[] = {3,7};
    __try { RaiseException(0xe0000042,0,2,args); }
    __finally { trace = (trace << 4) + 2; }
}
static NOINLINE int protection(Pointers* p, u32 code, u32 access, u32 offset) {
    Record* r = p->record;
    return r->code == code && r->count == 2 && r->args[0] == access && r->args[1] == (u64)(page+offset);
}
unsigned entry(void) {
    __try { inner(); return 41; }
    __except (select_code((Pointers*)__exception_info())) { trace = (trace << 4) + 3; }
    if (trace != 0x123) return 42;
    void* token = AddVectoredExceptionHandler(1,vectored);
    RaiseException(0xe0000043,0,0,0);
    if (!token || veh_hits != 1 || !RemoveVectoredExceptionHandler(token)) return 43;
    page = VirtualAlloc(0,8192,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    if (!page) return 44;
    u32 old;
    if (!VirtualProtect((void*)page,4096,PAGE_READONLY,&old)) return 45;
    __try { page[200] = 2; return 46; }
    __except (protection((Pointers*)__exception_info(),0xc0000005,1,200)) { if (page[200]) return 47; }
    if (!VirtualProtect((void*)page,4096,PAGE_READWRITE|PAGE_GUARD,&old)) return 48;
    __try { trace = page[300]; return 49; }
    __except (protection((Pointers*)__exception_info(),0x80000001,0,300)) { page[300] = 3; }
    if (page[300] != 3 || !VirtualFree((void*)page,0,MEM_RELEASE)) return 50;
    return PRINT("SEH filter/finally/handler=123 VEH=1 AV=write guard=once\n") ? 0 : 51;
}
