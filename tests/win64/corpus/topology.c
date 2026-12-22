#include "compat.h"
typedef struct { uintptr_t mask; DWORD kind, reserved; uintptr_t value[2]; } Relation;
_Static_assert(sizeof(Relation) == 32, "Win64 processor relationship");
typedef BOOL (*Topology)(Relation*,DWORD*);
typedef void (*Info)(uintptr_t*);
typedef DWORD (*System)(DWORD,void*,DWORD,DWORD*);

int main(void) {
    HMODULE kernel = GetModuleHandleA("kernel32.dll");
    Topology read = (Topology)GetProcAddress(kernel,"GetLogicalProcessorInformation");
    Info info = (Info)GetProcAddress(kernel,"GetNativeSystemInfo");
    System query = (System)GetProcAddress(GetModuleHandleA("ntdll.dll"),"NtQuerySystemInformation");
    if (!read || !info || !query) return 21;
    DWORD size = 0;
    if (read(NULL,&size) || GetLastError() != 122 || size != 35 * sizeof(Relation)) return 22;
    static Relation records[36];
    records[0].mask = 123;
    records[35].mask = 456;
    --size;
    if (read(records,&size) || GetLastError() != 122 || size != 1120 || records[0].mask != 123) return 23;
    size = sizeof records;
    if (!read(records,&size) || size != 1120 || records[35].mask != 456) return 24;
    unsigned cores = 0, packages = 0, nodes = 0, caches = 0;
    uintptr_t mask = 0;
    for (unsigned i = 0; i < size / sizeof(Relation); ++i) {
        const Relation* r = &records[i];
        if (!r->mask || r->reserved) return 25;
        if (r->kind == 2) { // CACHE_DESCRIPTOR: level, associativity, line size, size, type
            const unsigned level = r->value[0] & 255, line = (r->value[0] >> 16) & 0xffff;
            if (level < 1 || level > 3 || line != 64 || !(r->value[0] >> 32) || r->value[1] > 2) return 30;
            if (level == 3 ? r->mask != 255 : (r->mask & (r->mask-1)) != 0) return 31;
            ++caches;
            continue;
        }
        if (r->value[0] || r->value[1]) return 25;
        if (r->kind == 0) {
            if ((r->mask & (r->mask-1)) || (r->mask & mask)) return 26;
            ++cores;
            mask |= r->mask;
        } else if (r->kind == 1 && r->mask == 255) ++nodes;
        else if (r->kind == 3 && r->mask == 255) ++packages;
        else return 27;
    }
    uintptr_t native[6];
    info(native);
    if (mask != 255 || mask != native[3] || cores != 8 || cores != (DWORD)native[4] ||
        caches != 25 || nodes != 1 || packages != 1) return 28;
    WCHAR cpu[6];
    if (query(1,cpu,sizeof cpu,&size) || size != sizeof cpu || cpu[0] != 9 || cpu[1] != 6 ||
        cpu[3] != 8 || cpu[0] != (WCHAR)native[0] || cpu[2] != (WCHAR)(native[5] >> 48)) return 29;
    printf("topology cores=8 mask=ff package=1 numa=1 arch=AMD64\n");
    return 0;
}
