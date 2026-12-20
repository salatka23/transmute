#include "api.h"

IMPORT const u16* GetCommandLineW(void);
IMPORT int CreateProcessW(const u16*,u16*,void*,void*,int,u32,void*,const u16*,void*,void*);

static u32 spawn(u16* command) {
    u32 startup[26]={104};
    handle info[3];
    if (!CreateProcessW(0,command,0,0,0,0,0,0,startup,info)) return 3;
    if (!CloseHandle(info[0]) || !CloseHandle(info[1])) return 4;
    return 0;
}

u32 entry(void) {
    const u16 *s=GetCommandLineW();
    while (*s) ++s;
    if (s[-1]=='2') {
        handle f=CreateFileW(W("result.txt"),0x40000000,0,0,1,0,0);
        u32 written;
        if (f==(handle)-1 || !WriteFile(f,"grandchild",10,&written,0) || written!=10 ||
            !CloseHandle(f)) return 5;
        return 0x80000042;
    }
    u16 first[]=L"detached.exe 1";
    u16 second[]=L"detached.exe 2";
    return spawn(s[-1]=='1' ? second : first);
}
