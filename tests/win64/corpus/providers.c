#include "compat.h"
typedef DWORD (*Register)(const void*,void*,void*,uintptr_t*);
typedef DWORD (*Unregister)(uintptr_t);
typedef DWORD (*Configure)(uintptr_t,DWORD,const void*,DWORD);
typedef DWORD (*Transfer)(uintptr_t,const void*,const void*,const void*,DWORD,const void*);
typedef BYTE (*Enabled)(uintptr_t,BYTE,uintptr_t);
static DWORD called;
static void enable(void) { ++called; }

int main(void) {
    HMODULE a = LoadLibraryA("advapi32.dll");
    Register reg = (Register)GetProcAddress(a,"EventRegister");
    Unregister remove = (Unregister)GetProcAddress(a,"EventUnregister");
    Configure config = (Configure)GetProcAddress(a,"EventSetInformation");
    Transfer write = (Transfer)GetProcAddress(a,"EventWriteTransfer");
    Enabled enabled = (Enabled)GetProcAddress(a,"EventProviderEnabled");
    if (!reg || !remove || !config || !write || !enabled) return 21;
    static const DWORD guid[] = {0x42746171,0x4fe92741,0x8a615223,0xb7ec1d2b};
    static const BYTE bad[] = {5,0,'t','x','!'};
    static const BYTE good[] = {9,0,'t','x',0,4,0,128,42};
    static uintptr_t handles[1024];
    uintptr_t extra = 0;
    if (reg(NULL,NULL,NULL,&extra) != 87 || reg(guid,NULL,NULL,NULL) != 87) return 22;
    if (reg(guid,enable,&called,handles) || !handles[0] || enabled(handles[0],0,0)) return 23;
    const uintptr_t h = handles[0];
    if (config(h,99,NULL,0) != 50 || config(h,2,bad,sizeof bad) != 87 ||
        config(h,2,good,sizeof good) || !config(h,2,good,sizeof good)) return 24;
    if (write(h,guid,NULL,NULL,0,NULL) || write(h,guid,NULL,NULL,129,guid) != 87 ||
        write(h,guid,NULL,NULL,1,NULL) != 87 || called) return 25;
    for (unsigned i = 1; i < 1024; ++i)
        if (reg(guid,NULL,NULL,handles+i) || !handles[i] || handles[i] == h) return 26;
    if (!reg(guid,NULL,NULL,&extra) || extra) return 27;
    for (unsigned i = 0; i < 1024; ++i)
        if (remove(handles[i])) return 28;
    if (!remove(h) || write(h,guid,NULL,NULL,0,NULL) != 6 || config(h,2,good,sizeof good) != 87 || called) return 29;
    printf("providers=1024 sessions=0 callbacks=0 traits=1\n");
    return 0;
}
