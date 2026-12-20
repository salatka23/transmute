#include "api.h"

typedef int (*Init)(void*,u32);
typedef int (*Set)(void*,int,void*,int);
typedef int (*Get)(const void*,int*,void**,int*);
typedef int (*Query)(const void*,u16*,u32*);
typedef struct { u8 revision,zero;u16 flags; u32 padding; void *owner,*group,*sacl,*dacl; } Descriptor;
_Static_assert(sizeof(Descriptor)==40,"Win64 absolute descriptor size");
int entry(void) {
    handle mod=LoadLibraryW(W("advapi32"));
    Init init=(Init)GetProcAddress(mod,"InitializeSecurityDescriptor");
    Set set=(Set)GetProcAddress(mod,"SetSecurityDescriptorDacl");
    Get get=(Get)GetProcAddress(mod,"GetSecurityDescriptorDacl");
    Query query=(Query)GetProcAddress(mod,"GetSecurityDescriptorControl");
    if (!init || !set || !get || !query) return 1;
    Descriptor d;
    if (init(&d,2) || GetLastError()!=1305 || !init(&d,1))return 2;
    if (d.revision!=1 || d.flags || d.owner || d.group || d.sacl || d.dacl)return 3;
    int present=1,def=0;
    void* ptr=(void*)77;
    u16 flags=0; u32 revision=0;
    if (!get(&d,&present,&ptr,&def) || present) return 4;
    if (!set(&d,1,0,0) || d.flags!=4 || !get(&d,&present,&ptr,&def) || !present || ptr || def)return 5;
    const unsigned acl[]={0x00080002,0};
    if (!set(&d,1,(void*)acl,1) || !query(&d,&flags,&revision) || flags!=12 || revision!=1 ||
        !get(&d,&present,&ptr,&def) || !present || !def || ptr!=acl) return 6;
    if (!set(&d,0,0,0) || !get(&d,&present,&ptr,&def) || present) return 7;
    d.flags=0x8000;
    if (set(&d,1,0,0) || GetLastError()!=1338)return 8;
    unsigned relative[]={0x80040001,0,0,0,20,0x00080002,0};
    if (!get(relative,&present,&ptr,&def) || !present || ptr!=relative+5 || def)return 11;
    relative[4]=19;
    if (get(relative,&present,&ptr,&def) || GetLastError()!=1338)return 12;
    if (init(0,1) || GetLastError()!=87)return 9;
    return PRINT("guest security descriptor fields OK\n") ? 0 : 10;
}
